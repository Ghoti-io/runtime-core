# Design

**Current boundary status:** Story 12 adds an engine-neutral mixed-engine
boundary activation protocol. The API keeps foreign exception identity opaque
and preserves boundary/instance state across resumable pauses. It does not own
or dereference cross-heap handles; the handle table is `b/handles.h`, described
under "B, part 5" below.

A resumable boundary temporarily promotes its enclosing nested native
activation so polls may pause while a continuation is live. That promotion is
owned by the boundary activation and is removed in the common activation-drop
path, on both normal return and unwind. A native callback that continues after
the boundary is gone therefore remains pause-denied until it returns.

**Status:** In progress. Describes what exists: the scaffold; all of B (groups,
contexts, options, keys, memory accounting, requests and ports, the poll, `run`
and `resume`, the budgets with their fuel scopes, and root sources); and all of
A (the guest stack, engine descriptors, the abstract frame, the frame walk and
scopes, activation records, the unwinder and budget scopes), and context
snapshots (the snapshot object and the hooks on keys, and the guest stack's own
hooks), and the sampling profiler (an OBSERVE service with an optional timer). What is not here is the collector, the JIT and the debugger, each a
library of its own. The AD-n numbers (AD-1 to AD-26) name the architectural
decisions, and the CAP-n numbers the capabilities, that the runtime libraries
share, so that each library cites one by the same name; the text around each citation states the rule it applies.

## What this library is

`runtime-core` is the kernel of a microkernel: B (the execution context) and A
(the frame protocol), and no language and no service. Services (the heap, the
debugger, a profiler) register on B's poll by key, engines push frames through
A, and codegen emits against A's formats. The kernel never calls any of them
(AD-1). That is what keeps A from becoming shaped like one language: if the
kernel knew Tang's value type, the second engine would have to bend to it.

## Why one library, with two layers

A and B ship together, with separate headers (AD-3). The interface between
them is not known yet: what A needs from B will be settled by the first
engine, and splitting into two libraries now would freeze that interface in a
version number before anything has used it. The layering is real, though, and
it is enforced rather than remembered: an `a/` header may include `b/`, and
never the reverse (`check-direction`). When a real second consumer wants B
without A, the directory boundary is where the library splits.

**Rejected: two libraries from the start.** It would make the A-to-B interface
a released one before it had a client, and every change to it a coordinated
bump of two versions.

**Rejected: one flat header directory.** A single layer of headers cannot say
which part is frozen and which is free to change, and cannot be checked for
direction.

## Why labels, and why by directory

Each boundary has its own stability rule (AD-14): B is the C embedding API and
is frozen at the first tag; A's engine-facing headers, the stack-map, deopt and
barrier-descriptor formats and the IR are `free`, so a consumer requires the
exact version it was built against. A single rule would either freeze the
internals that must still move or let the embedding API break.

The label is a `@stability` tag in each header and `check-labels` fails a
header without one. It also fails a header whose label disagrees with its
directory (top level and `b/` stable, `a/` free). The directory is the
contract; a label that could be chosen freely would be a label that could be
chosen wrongly.

**Rejected: a labels table in a document.** A table that lists the headers is
not read by anything, and a new header is added to it by someone remembering.

## Why the edge gate reads two places

`core` must not depend on any service, on codegen, on an engine, or on ctang
(AD-2), so that it can be used on its own. `check-edges` checks every `#include` under `src/` and
`include/`, and the `NEEDED` list of every built shared object. Neither alone
is enough: the `#include` lines can be clean while a `.so` still links a
library through a build flag, and a link line can be clean while a header
reaches for a forbidden one. It is an allowlist (cutil and this library), so a
new forbidden library needs no edit to be caught.

**Rejected: checking the pkg-config manifest.** `Requires:` says what the
`.pc` file claims, and the gate exists because that claim can be wrong.

## Why every gate has a self-test

A gate that has never been seen to fail may measure nothing. `check-gates`
runs each real script against `tests/gates`: a planted defect that must fail
and name its offence, a control that must pass, and an empty tree that must
fail rather than report success over zero files. The link-line check builds a
real shared object against a stub forbidden library, so `readelf` reads a
genuine `NEEDED` entry rather than a fixture's idea of one.

**Rejected: testing the gates by hand when they are written.** It proves the
gate worked once, and says nothing when a later edit makes it vacuous.

## The result vocabulary and ERR_GUEST

The suite's nine result constants are unchanged and keep their numbers.
`GRCORE_ERR_GUEST` is appended before the count: it is returned when guest
code ends in an uncaught exception or a Wasm trap (AD-13), and the reason is
read from the context. Folding it into `ERR_INTERNAL` would make "the guest's
program threw" and "the runtime's invariant failed" one result, and a host
that must tell them apart could not.

## B, part 1: groups, contexts, options, keys, accounting

The first half of B is the object a host holds and the rules about who may
touch it. It has no `run`, no poll and no requests yet; those attach to it in
later stories, which is why the lifecycle's internal transition function
exists now and is tested exhaustively.

**Groups and contexts.** A context belongs to one group from creation (AD-7)
and a group refuses to be destroyed while it has contexts. The count is
atomic because contexts of one group are created and destroyed on different
threads. A group takes a base allocator and page provider and frees with
them; the group and each context own counting wrappers over that same base
allocator and provider. Destroying a group needs quiescence: no context of it
may be created or destroyed concurrently.

**Options, not `_Limits`.** Every cap a context enforces is set through an
opaque options object (AD-13), with a setter and a getter each. An unset
budget is `GRCORE_UNLIMITED`, the largest `uint64_t`, so that no real budget
can be mistaken for it. Creating a context deep-copies the options, so
changing them afterwards cannot change a context that exists.

| Cap | Setter (`grcore_options_set_*`) | Default | Past it |
|---|---|---|---|
| Fuel | `fuel` | unlimited | exhausted once more is used than the budget |
| Memory | `memory_bytes` | unlimited | an allocation that crosses it is served and posts the request |
| Memory reserve | `memory_reserve` | 262144 bytes | an allocation past budget and reserve is refused, which a core call reports as `GRCORE_ERR_LIMIT` |
| Guest call depth | `guest_depth` | unlimited | entering one more frame is `GRCORE_ERR_LIMIT` |
| Native call depth | `native_depth` | unlimited | as guest depth |
| Native stack | `native_stack_bytes` | unlimited | the stack limit is the stack pointer at `run` less the budget |
| Persistent handles | `persistent_limit` | 4096, at most 1048576 | one more is `GRCORE_ERR_LIMIT` |

Everything else a context grows (stack frames, fuel scopes, shared regions,
attached type registries, slots) is charged to its memory meter, so the
memory budget is its cap and growth past it is `GRCORE_ERR_LIMIT`. The
cross-context handle limits (`grcore_handles_set_limits`) are not a context
option: the table is the group's and shared by its contexts, so they are set
on the group, as its region pages are.

**Keyed options carry a service's own caps (AD-19).** A service (an engine,
a debugger) keeps its configuration under its own key with
`grcore_options_set_keyed`; the bytes are copied at create and read back with
`grcore_context_options` and `grcore_options_get_keyed` when the service
attaches. Core never interprets them (AD-1). This is where an engine's caps
live, such as how many handles one callback scope holds, and the engine owns
both the setter it publishes over its key and the test that its cap is
enforced one past its value. A debugger's protocol caps are the input of a
pure function and stay a `_Limits` struct in that library, as below.

**Rejected: a `_Limits` struct.** A field added to a struct breaks every
caller that built one. A `_Limits` struct is for parsers and validators,
whose limits are inputs to a pure function.

**Keys.** A key is a static object, identified by its address, carrying a
cardinality, a phase and a destructor (AD-19). A context stores
`(key, value)` pairs in registration order and knows nothing about what they
are (AD-1). A NULL value is refused, so a NULL lookup always means absent.
Teardown runs destructors in reverse registration order, so that a later
registrant, which may depend on an earlier one, is released first (AD-20).
Lookup is a linear scan: a context holds a handful of registrations, and the
scan beats a hash on that size and needs no extra allocation.

**Lifecycle.** The four public states hide a fifth configuration: "parked"
means either not inside `run`, or inside a host call bracketed by park and
unpark, and only the first can migrate (AD-20). The context stores the five
configurations; the public state folds the two parked ones. There are exactly
eight legal edges, held in one table behind one checked function, which the
tests walk over all 25 pairs.

**Ownership.** One owning thread at a time (AD-6): the creator, until
`release`. The owner is an atomic word; `release` stores zero with release
ordering and `acquire` compare-and-swaps with acquire ordering. Everything
else about a context is plain data guarded by that protocol, so a hand-off
using only those two calls is race-free and ThreadSanitizer checks it (the
test writes a plain variable on one side and reads it on the other).

**Rejected: a mutex per context.** A context is single-threaded by design, so
a lock would protect nothing the ownership protocol does not, would cost on
every access and would hide a violated protocol instead of refusing it.

**Rejected: an ownership token the caller holds** (a handle passed to every
call). It would make a thread's identity something the host must carry and
could forge or lose. The thread id is assigned lazily from a global atomic
counter on a thread's first call, so it needs no platform thread API and is
never reused within the counter's range: a thread that exits while owning a context
leaves it owned by an id no later thread can take. The counter is a pointer wide, so on
a 32-bit target it wraps after 2^32 threads have been created in one process, and an id
is issued again then; no process is expected to create that many. A host should release or destroy a context before
its thread ends. A paused context the host abandons can still be destroyed by
its owner.

**Accounting.** B does all memory accounting (AD-20). A meter is three atomic
counters: bytes in use, the high-water mark, and live blocks. A counting
allocator wraps a base allocator, and a counting page provider wraps a base
page provider; each charges one meter. A group has one pair, and each context
has its own, so services and engines that allocate through the context's
allocator are metered exactly. The allocator prefixes each block with a header
the size of `max_align_t` that records its size; a page mapping counts as one
block. A base allocation that fails changes no counter. The context's own
struct and its registration table come from the base allocator uncharged: they
are the runtime's, not the guest's. `grcore_group_base_allocator` hands that
base allocator to a caller that carries its own charge
(`grcore_context_charge_external`, part 8): a block that outlives its context
cannot be freed through the context's allocator, and one taken from the
group's would be counted on both meters. Context-independent code is charged to
the group (AD-13); how a context's usage rolls up into its group's is the
nested-budget story's decision.

**The test against the budget and the charge are one step.** The counting
pair reserves the bytes on its meter with a compare-and-swap that also tests
them against the budget and its reserve, and only then asks the base; a base
that fails gives the reservation back. Before, the test was a load and the
charge a later add, so two threads allocating through one meter could both
see room for the last bytes and both take them. A context has one owner, so
that could not happen to a context's meter, but a group's is shared by every
thread that compiles or loads for the group's contexts. A reading of the
meter taken during an allocation whose base then fails may include its bytes
for that moment.

**The group's meter is a payer of its own** (AD-13, AD-20). Three things are
charged to it and to no context: what group-level code allocates through
`grcore_group_allocator`, what it maps through `grcore_group_page_provider`,
and bytes a host library holds on behalf of several contexts at once (a
compiled module two contexts share, an engine's shared code cache), which it
charges with `grcore_group_charge` and gives back with `grcore_group_release`.
A shared module is therefore counted once, on the group, however many contexts
use it. A charge is bytes, not a block. `grcore_group_memory_charged` reports
what is charged and not released; a release of more than that is refused and
changes nothing, so a host's mistake cannot take the meter below what its
allocations hold. A group with bytes still charged cannot be destroyed, as one
with contexts or ports cannot.

`grcore_group_set_memory_limit` gives the meter a limit, unlimited by default.
An allocation, mapping or charge that would pass it is refused (NULL, or
`ERR_OOM` from a charge) and counted in `grcore_group_memory_refusals`. A
group has no reserve and no memory request: a request is how a running
context is told to stop, and a group runs nothing, so its limit is a hard
one. Lowering it below what is in use takes nothing away and refuses new
charges until enough is released. Every one of these entries, and the
group's allocator and provider, may be used from any thread, including one
that owns no context, and from several at once. `test_group_meter.cpp` runs
eight such threads allocating, mapping, charging and releasing, and checks
that the meter returns to where it started (under TSan that is also the race
check). Eight more threads race for room under a limit that fits one
charge, and the high-water mark must not pass the limit; with the test and
the charge as separate steps, that fails.

**Page provider.** `runtime-heap` and `runtime-jit` obtain pages only through
the provider the context hands them (AD-13), so their memory is counted
without either library knowing how. The default is anonymous `mmap`,
zero-filled and read-write. A size that is zero or not a page multiple returns
NULL. A provider also has a trailing `protect` member, `grcore_page_protect`
being the checked call: it flips a mapping between read-write and read-execute
(never both, AD-13), which is what a JIT does once after filling its pages.
NULL means unsupported and is `ERR_INVALID`; a provider that reports failure is
`ERR_IO`. The default uses `mprotect` (`VirtualProtect` on Windows, which has
run under wine and not yet on a Windows machine), and the counting provider
forwards the call
unchanged and charges nothing, since protection moves no bytes. The member is
an addition to a `stable` header, made because a JIT cannot exist without it;
nothing was released, and a provider states its own `size`, so one written
before the member existed has it absent (see "The other caller-filled structs
state their size", below).

## B, part 2: requests, the poll, `run`, budgets and migration

The second half of B makes a context do something and lets the outside stop
it. It adds four headers under `b/` (`request.h`, `poll.h`, `run.h` and
`budget.h`), all labelled `stable`, and edits `key.h`, `options.h` and
`group.h`.

**Requests are the one cross-thread operation (AD-4).** Another thread never
touches a context: it posts a *request kind* through a *port*. Five kinds are
the core's: terminate, time, interrupt, fuel and memory. Fuel and memory are
*derived*: they are recomputed from the budgets at every slow poll, so they
are levels that cannot be lost and cannot be posted. Time and interrupt are
*edges* the host acknowledges: `resume` clears the ones that paused the context
(the pause's keys name them), so a time or interrupt that arrived while another
key paused it, or after the pause, is still pending at the next poll, and a run
that ends clears the ones that arrived after its last poll. Terminate is sticky
until `run` returns (AD-21). A service defines its own kinds against its own
key (`grcore_context_request_kind`), which is what makes every bit of the
request word attributable (AD-19), and it clears them itself.

**The request word and the overflow set.** Kinds below 63 are bits of one
atomic 64-bit word, which is all the poll's fast path reads: one load and one
branch, no mutex. A kind at or above 63 lives in a bit set beside the port,
guarded by the port's mutex, and is announced by the word's top bit. So any
number of kinds is allowed, memory permitting, and the fast path is the same
instruction sequence however many exist; only a service that asks about an
overflow kind pays for the lock.

**Ports.** A port is reference-counted and owned by the group, and it is
charged to the group's meter, because it can outlive the context it points at.
It holds a mutex, a condition variable and a context pointer that is cleared
under the mutex when the context is destroyed. A post takes the mutex, sets
the bit and signals; if the context is gone it is refused with `ERR_INVALID`
and touches nothing, so a late post against a dead context is harmless and the
last release frees the port. A context that is waiting (`grcore_context_wait`)
sleeps on that same condition variable, and a post sets its bit under the same
mutex, so a wake cannot be missed. The group refuses to be destroyed while a
port is live. The mutex is the reason this library now links `-pthread`.

**The clock a timeout is measured on.** A timeout is a length of time on the
monotonic clock, on every platform. `src/b/cond_clock_internal.h` is the one
place it is measured. A wait takes its deadline once, then loops: it tests its
condition, tests the deadline, and sleeps. Only the deadline test ends a wait as
timed out. A condition wait that comes back early, for whatever reason, sends
the loop round again.

The sleep under the loop is the platform's part. On POSIX the condition is made
on `CLOCK_MONOTONIC` and `pthread_cond_timedwait` takes a time on it.
winpthreads (MinGW) accepts only `CLOCK_REALTIME` for a condition and answers
`EINVAL` for `CLOCK_MONOTONIC`, so an absolute deadline there would move with
the system clock. It has `pthread_cond_timedwait_relative_np`, which takes a
length and reads no clock, and that is the sleep on Windows. If the condition
wait fails outright, the sleep lets the mutex go for ten milliseconds and
returns, so the loop neither spins nor gives up early, and a signal missed
meanwhile is seen by the next test of the condition.

Before, a Windows deadline was on the system clock, and any end of the
condition wait but a signal was taken as the timeout. For a wait on a region's
word (part 14) that is worse than a wrong length: by the time the caller hears
"timed out" the waiter has left the queue, so a notify sent before it can wait
again wakes nobody. The recheck therefore happens while the waiter is still
queued. A test hook answers for the condition wait (`grcore_cond_test_hook`), so
that early and failed sleeps can be forced. The profiler's timer thread uses the
same loop.

**Waking a follower.** A context may follow another of its group
(`grcore_context_follow`): a terminate or a time request posted to the leader is
set on the follower too. The follower may be on another thread, and it may be
blocked, in `grcore_context_wait` or in a wait on a region's word, so setting
its request word is not enough: its port is signalled as well. Setting the word
alone, as this library first did, left a follower with no timeout asleep after
its leader had been terminated.

Signalling takes the follower's port mutex, and the post already takes the
leader's, so the order of locks has to be settled. It is: a region's mutex, then
the group's follow lock, then one port's mutex. The argument that nothing can
deadlock is in three parts.

- *No thread holds two ports' mutexes.* Two contexts may follow each other, and
  then two posts would take the same two mutexes in opposite orders. A post of
  a stop request instead takes the follow lock first, sets the word and signals
  under the leader's port mutex, lets that go, and then takes each follower's in
  turn.
- *No thread takes the follow lock while it holds a port's mutex.* Whether a kind
  is one that followers receive is known from the kind alone, so a post decides
  it before it takes the port's mutex. The other holders of the follow lock
  (following, the sync at the start of a run, creating a port, and destroying a
  context) hold no port's mutex when they take it, and none takes a region's
  mutex under it.
- *A notify holds its region's mutex throughout*, because the waiter's node and
  port must stay (part 14). It takes the follow lock under it when the kind an
  asynchronous wait posts is a stop request, and that is the first lock of the
  order.

What the follow lock guards makes the rest safe. A context's port is created and
let go under it, and destroying a context takes it, before the context leaves
its port and again before it leaves its followers. So from the moment a post has
found its context until it has woken the last follower, neither the context nor
any follower, nor a follower's port, can go away, although no port's mutex is
held across. No wake is lost either. A follower tests its word under its port's
mutex and sleeps on the condition, which lets the mutex go; the post sets the
word and then takes that mutex to signal, so it signals after the test only if
the follower already sleeps. A follower that has no port yet creates one under
the follow lock and tests its word afterwards: either the post saw the port, or
the follower sees the word. The cost is on the post of a stop request, which took
the follow lock before too. Every other post, and the poll, is unchanged.

**Rejected: a mutex or a condition variable on the poll.** The poll runs at
every loop back-edge and function entry. A lock there would cost on a path
that is nearly always empty, and the JIT cannot emit one inline.

**Rejected: a posted request that mutates guest state.** A foreign thread
writing into a running context would race the guest. A request only sets a
flag; the owner reads it at a poll and decides.

**Rejected: one request word per kind.** It would make the fast path a loop,
or a wider load, and the number of kinds would be fixed by the layout.

**The poll and its four phases (AD-5).** A poll with a request pending takes
the slow path, which `core` owns: DECIDE, ACT, OBSERVE, YIELD, in that order.
A service registers a handler under a key whose phase says which. DECIDE
handlers *vote* (continue, pause or unwind; the strongest wins), and the votes
are levels: they are made again at every poll. ACT carries the verdict out (a
collector runs here), OBSERVE is read-only, and YIELD runs only when the
verdict is continue and may still raise it. A handler is given an opaque
`GRCORE_PollCall`, never an API that allocates, so DECIDE and OBSERVE cannot
reach a collection point.

**Verdicts do not depend on handler order.** A vote is stored against the
handler's *registration index* (the built-in kinds first, then each
registration), not appended in the order handlers ran. The winning key list
and the unwind result are read off that table afterwards in index order, so
what a pause reports is "built-in keys by kind, then registration order"
whatever order DECIDE ran in. The phase-shuffle mode runs DECIDE and OBSERVE
in a seeded random order to prove it: a handler whose vote depends on who ran
before it produces two different key lists over 64 seeds, and a test plants
exactly that and watches it be caught. The same planted handler looks fine
with the mode off, which is why the mode exists.

**What is pending does not depend on handler order either.** A service clears
its own request in its handler (the profiler, the JIT's tier-up, the debugger do),
and a handler that ran after it used to be told the request was gone, so who saw a
request depended on who ran first. The poll now copies the request word and the
overflow set when it starts (the copy is sized when a kind is defined, so a poll
still never allocates), and `grcore_pollcall_pending` and the built-in keys read the
copy: every handler of one poll is told the same thing, a post that arrives while
the poll runs is told at the next poll, and `grcore_context_request_pending` stays
the live read for the owner outside a poll. The shuffle tests plant a handler that
reads the live state and catch it as two different answers over 64 seeds; the
lang-tang profile test, which had been written around the one order that worked, is
now run under sixteen seeds and must give one report.

**Rejected: handler-registration order for verdicts.** The first service to
register would then win every tie, and two services could change each other's
behaviour just by being loaded in a different order.

**Memory defers its verdict by one poll.** The allocator that takes the
context past its budget is still served, from a bounded reserve
(`GRCORE_DEFAULT_MEMORY_RESERVE`, 262144 bytes), and raises the memory
request. Because the collector is an ACT handler and ACT follows DECIDE, the
first poll over budget tells ACT handlers to reclaim and votes nothing; if the
context is still over afterwards, the next poll votes to pause. Going back
under the budget clears the mark. Past the reserve the allocator returns NULL
and charges nothing (the caller's `ERR_OOM` or `ERR_LIMIT`); the refusal is
counted. The check and the charge are not one atomic step, so only the owning
thread's own allocations are exact, which is all a context needs.

**`run` and `resume`; why a pause is not a longjmp.** `run` takes an *entry
function* the engine supplies and returns `OK` with an outcome of finished or
paused; an unwind returns `ERR_LIMIT` or `ERR_GUEST` and the reason is read
from the context (AD-13). A pause leaves no host C frame above `run`: the
entry sees a pause verdict, saves its position in its own state (a real
engine keeps it on the guest stack) and returns `STEP_PAUSED`, and `resume`
calls the same entry again. That is what makes it legal to release a paused
context and acquire it on another thread (AD-20), which the tests do many
times over. `run` checks what the entry reports against what the poll
decided: an entry that returns paused without a pause verdict, or finished
after one, is a bug that would otherwise leave the context in a state no later
call can interpret, so it is `ERR_INTERNAL` and the context is left parked
outside `run`.

**Rejected: pause as a C `longjmp` or a second native stack.** It pins the
thread, so the context could not migrate, and a stack that outlives its
frames is a per-context native stack segment, which is kept possible behind
A's guest-stack abstraction for a later, deliberate step.

**Persistent handles (RC-6).** Host code keeps a value of a context's own
heap past a callback through the context's persistent-handle table
(`b/persistent.h`), one table per context, never through an engine's private
one. A live entry is a precise root, enumerated after the root sources, in
the codec its creator named, because one context may run engines with
different value words. A collector that walks the sources itself, to decode
each by its source's codec, asks for the entries after them
(`grcore_context_enumerate_persistent`). Tokens carry a generation from a counter that only
goes up, so a released token stays stale after its slot is reused. The host
may revoke entries. A revoked one keeps its slot as a tombstone until the
holder releases it, so the holder can tell "revoked" from "released". The
live count is limited by an option, and the table is on the context's memory
meter. Entries created or set since the collector last aged the table are
kept on a young list, so a minor collection need not visit the whole table.
A snapshot is refused while an entry is live, and so is a restore into a
context that holds one: a host's handle names a value of the heap a restore
replaces.

**Index masking (AD-24 as amended).** A bounds-checked access to
guest-indexed storage replaces its index, after the check passed, by one
computed without a branch: the index when it is in range, 0 when it is not.
A mispredicted check then reads the first element and nothing past it. The
sequence is core's, once, as inline functions in `b/masking.h`, so every
engine's C helpers use the same one and the compiled tier emits the same
(RJ-3). On AArch64 the mask passes through a CSDB barrier, because the
compiler may emit the arithmetic as a conditional select. The policy is an
option, on by default, fixed into a context when it is created: compiled code
built under one policy must not run under the other. A host that isolates
contexts by process may switch it off. It is defense in depth; a context is
not a side-channel boundary.

**Rejected: a policy a live context can change.** Code compiled while it was
on would keep masking after it was switched off, and code compiled while it
was off would not mask after it was switched on, which is the case that
matters.

**The runtime poll (AD-21).** A native whose work the guest controls (a
regex, a sort, a copy) calls `grcore_runtime_poll` every bounded amount of
work. It charges that work as fuel, then polls. A native cannot return to the
host from the middle of C code, so a pause verdict is *deferred*: the poll
returns `GRCORE_OK`, every handler is told CONTINUE (so one that acts on a
pause acts once, at the poll that takes it), YIELD is skipped (the guest is
due a pause, not idle time), the requests whose keys voted pause are posted
again, and `grcore_context_pause_deferred` is true until the next slow poll of
a guest frame, which decides afresh and takes it. A resumable native that is a
long loop reads that flag at a work-unit boundary and returns its engine's
`PENDING`, so the run pauses within the native's work bound and resumes to the
result it would have reached uninterrupted. Unwind verdicts act at once:
terminate and a budget unwind return the unwind result here, and terminate
stays pending until `run` returns.

**When an allocation fails (AD-21).** An allocation past the budget is
served from the reserve and posts a memory request; one the reserve cannot
serve returns NULL and counts a refusal. What happens next depends on whether
the engine can poll there. Where it can (an interpreter's or a compiled
operation's own allocation), it puts the frame back at the start of the
operation's current dispatch step and takes `grcore_allocation_poll`: a guest
poll that always takes the slow path, asks the collector to reclaim, and in
which the memory key votes pause. The host sees the memory key, may raise the
budget, and resumes; the engine retries the step, which is why the frame must
hold nothing of it. An unwind voted there (terminate) wins, and inside a
nested activation that cannot pause the pause is a limit unwind. Where it
cannot (an opaque host function, a callback's C frame, a C loop), the function
sees NULL and fails, and the engine calls `grcore_context_unwind_out_of_memory`
and returns `UNWOUND`: the run ends with `ERR_LIMIT`,
`grcore_context_unwind_reason` reads out-of-memory, no handler is asked, and
no guest handler runs on the way out. A later slow poll in the same run
unwinds again rather than ask handlers who could not undo it.

**Rejected: retrying inside the allocator.** Core's allocator cannot pause:
it is called from C frames core cannot see, and a pause needs the engine's
position to be one it can resume from. Only the engine knows where its
dispatch step starts.

**Rejected: a pause in a native becomes a limit unwind.** That was the first
rule. It made a tiny fuel budget or a host's interrupt end a program whenever
the moment fell inside a sort or a regex, which is most moments in some
programs, and it made the outcome of a run depend on where the native's work
units fell. A deferred pause costs a flag and a re-post.

**An operation that cannot pause calls the opaque runtime poll.** Deferring
is right only where the native will reach a point it can stop at. Some work
the guest sizes runs inside one step the engine cannot leave: a copy, a
repetition or a comparison inside one instruction of an engine that pauses
only between instructions, or a host callback's own polling. A pause deferred
there waits for all of that work, which the program controls, so the
operation would be stopped only by terminate or the memory budget.
`grcore_runtime_poll_opaque` is the poll for such an operation. It is the
runtime poll with AD-5's rule for a nested activation that cannot pause: a
pause verdict, including one an earlier runtime poll deferred, becomes an
unwind with `ERR_LIMIT`, and the keys that asked stay readable as the reason.
An engine that can abandon the operation and re-run it on resume (rolling
back what it did) is resumable, and uses the deferring poll instead.

**Fuel, depth.** Fuel is exhausted when *more* has been used than the budget,
so a budget of N pays for exactly N units. Use is kept when the budget is
raised, so raising by k buys k more. Depth is enforced where it is entered
(`ERR_LIMIT`, depth unchanged).

**The fast path checks no state.** A poll with nothing pending returns at once
after one load, so a poll made outside `run` is only noticed when something is
pending; the slow path then refuses it. The owner of an engine calls the poll
only from inside its entry function, and a check on every call would cost the
branch the JIT's inline test must not pay. The poll also does not check for a
NULL context.

**A key states its size, so the struct can grow (AD-14, AD-19).** A
`GRCORE_Key` is a public fixed-layout struct that every library defines as a
static initialiser, and it has grown twice (`poll`, then the three snapshot
hooks), each time forcing an edit of every static key in every library. After
the first release a new trailing field would also be a binary break: a key
compiled before the field existed cannot be told from one with garbage in it.
So the first member is `size`, the `sizeof(GRCORE_Key)` of the header the key
was built against, and the initialiser macro `GRCORE_KEY_INIT(...)`
(`{ sizeof(GRCORE_Key), ... }`, a constant expression in C17 and C++20) writes
it, so a definition cannot forget it. The core reads a member after `destroy`
only through accessors that check `size` covers the member's end
(`GRCORE_KEY_HAS`) and take an absent one as NULL; `name`, `cardinality`,
`phase` and `destroy` are the first-generation layout, `GRCORE_KEY_MIN_SIZE`,
and are always read.

Registration (`grcore_context_register` and `grcore_context_request_kind`)
calls `grcore_key_valid` and refuses with `ERR_INVALID`, before anything is
read or stored, a key whose `size` is below `GRCORE_KEY_MIN_SIZE` (which
includes zero, the forgotten size) or is not a multiple of the struct's
alignment (no `sizeof` can be). A `size` larger than the core's struct is
*accepted* and the members past the ones this core knows are ignored: a newer
library on an older core should lose a hook, not the whole key, so every future
member must be one whose absence is a defined degradation (a hook not run),
never a requirement. A definition written in the old positional form starts
with a string where there is now a `size_t` and does not compile, which is the
intended one-time break; the five libraries' keys, tests, examples and the
planted-defect patch were converted in the same change.

Rejected: a *trailing* size or version (code built before it was added never
wrote it, so it is garbage to the reader and indistinguishable from a real
value); a version number (it is bumped by hand, says nothing about which
fields exist, and two numbers must be compared where one size answers
directly); a pointer to a vtable (a second static object per key, an
indirection on the poll's per-key loop, and the key's identity, its address,
would be the pointer's holder and not the data); designated initialisers only
(nothing makes a caller write `.size`, C++20 requires declaration order and
forbids mixing positional and designated forms, and an omitted size is found
only at run time); and keeping the trailing, zero-filled scheme (the status
quo, which cannot be told from garbage and breaks every definition for the
`-Wextra` warning on each new field). The tests (`test_key_size.cpp`) build
older-layout keys as a heap block exactly as large as their `size`, so a read
past the end is a finding under ASan and Valgrind, and arm every member after
the stated size with a tripwire, so a core that ignores `size` fails a plain
run.

**The other caller-filled structs state their size.** `GRCORE_Key`'s rule (above)
applies to every public struct that a host or another library *defines* and the
core *reads*, and that has grown or can grow at the end:
`GRCORE_EngineDescriptor`, `GRCORE_PageProvider`, `GRCORE_RestoreEnv` and
`GRCORE_RootSource`. Each has a leading `size` written by an initialiser macro
(`GRCORE_ENGINE_DESCRIPTOR_INIT`, `GRCORE_PAGE_PROVIDER_INIT`,
`GRCORE_RESTORE_ENV_INIT`, `GRCORE_ROOT_SOURCE_INIT`), a `..._MIN_SIZE` (the
first-generation layout: through `decoder`, `unmap`, `lookup`, `enumerate`), a
`..._HAS(p, member)` that says whether `size` covers a member, and a `..._valid`
function, which registration, group creation and restore call before anything
is read. A member after the minimum is read only where `size` covers it, an
absent one being NULL (a descriptor's `roots` and `unwind`, a provider's
`protect`, an environment's `entry`, `entry_state` and `pause_file`); a `size`
below the minimum, zero included, or off the struct's alignment is refused with
`ERR_INVALID`; a larger `size` is accepted and the unknown tail ignored. The
reasons and the rejected alternatives are the key's. Three points are specific:
a provider and an environment are often filled by assignment to a zeroed
struct, so their macro is also the starting point of that (`size` is part of the
initialiser, and a `{}` left at zero is refused, not read); the core's own
counting provider is built at full size, and forwards `protect` only if the
provider under it states one; and `GRCORE_RootSource` has no member after its
first generation, so its tests cover the rule (initialiser, refusal, a newer
size) but have no older layout to copy. `GRCORE_RestoreEnv` is the one of the
four that has already grown (`entry`, `entry_state`, `pause_file` after
`lookup`), which is why it is here and not left to zero-filling. Not given a
size: the contexts, options, groups and ports (opaque, built by setters,
AD-13), the root *visitor* (built by the collector and read by sources, and
without a member after the first generation), and A's `free` formats, whose
reader and writer require the same release (AD-14): the code-metadata tables
(which `runtime-jit` writes, and which carry a format version of their own) and
the layout descriptor (which the core writes). The tests
(`test_engine_size.cpp`, `test_page_size.cpp`, `test_restore_env_size.cpp`,
`test_root_source_size.cpp`) follow `test_key_size.cpp`: older-layout copies as
heap blocks exactly as large as their `size`, armed tripwires past the stated
size, a full-size control for every refusal, and a larger-size case.

## A, part 1: the guest stack, engine descriptors, the abstract frame and scopes

The first half of A adds three headers under `a/` (`engine.h`, `stack.h` and
`frame.h`), all labelled `free`: a consumer requires the exact version it was
built against (AD-14). They may include `b/` and the top-level headers, and
nothing in `b/` includes them; only the umbrella does. Before this a paused
context had nowhere to keep its position, no consumer could read a frame
without knowing the engine, and a poll could not say where in the guest it
was.

**The guest stack is a byte buffer of frames, named by offsets (AD-8, AD-17).**
A call from guest code to guest code pushes a frame, so an interpreter never
recurses in C to make it, and a pause is just a return: the whole position is
data on the stack. A frame is a 72-byte header (the caller's offset, the poll
identity, the frame size, the engine id, the slot count, the engine's function id
that pairs the frame with compiled code, a tag, where in a host callback
the frame is, and the frame's kind) followed by 64-bit slots. A
consumer holds a `GRCORE_FrameRef`, an offset, never an address, because the
stack grows by allocating a bigger buffer, copying and freeing the old one.
`grcore_stack_slots` hands out an address anyway, for an interpreter's inner
loop, and the header says in one sentence when it dies: at the next push, pop,
reserve or poll, each of which is a GC point. The interface is opaque
(`GRCORE_Stack`, `GRCORE_FrameRef`, accessors), so a per-context native stack
segment (option (c), reserved by AD-8) can later sit behind the same calls.

Growth copies instead of calling `realloc` on purpose. `realloc` may extend in
place, in which case a bug that holds a slot address across a push would pass
every test and fail in production the first time the allocator moves the
block. A copy always allocates the new buffer before freeing the old one, so a
move always changes the address, and `grcore_stack_set_always_move` makes
every push a move so that a test does not have to wait for growth to find the
bug. A tag in each header, derived from the frame's offset, makes a
reference that was never a frame (a stale offset, a number someone typed, the
middle of a slot) fail the check with high probability. It is a guard against
accidents, not against a hostile caller, and the header says so.

**The stack is per-context state registered by key (AD-1, AD-19).** The first
`grcore_engine_register` creates it and registers it under a cardinality-one
key of A's whose destructor frees it, so B created a context without knowing A
exists and B's headers do not include A's. It is created at engine
registration because registration is refused while the context is running, and
the stack must exist before the first push. Everything is allocated through
the context's counting allocator, so it is charged to the context: a growth
the memory budget refuses returns `ERR_LIMIT`, any other refusal `ERR_OOM`,
and in both the stack and the depth are as they were. The exception is the
bookkeeping of compiled code (the code registry, the entry slots, the retire list
and the deopt reservation): that is the engine's and not the program's, so it is
allocated through the group's allocator and is not on the context's budget (the
compiled-code pages themselves are the engine's to map through the group's page
provider, for the same reason). A push enters the
guest-depth budget and a pop leaves it, so the depth limit counts frames, as
ctang's does (AD-16, AD-21). The stack migrates with the context, so a context
paused with frames can be released on one thread and resumed on another, and
the migration test checks the output against an uninterrupted run.

**An engine descriptor says what a frame means (AD-18).** Every frame header
names its engine, and the engine registered one static descriptor: its name,
the kind of each slot (`RAW`, or an engine `VALUE`), a locator that names a
poll identity as a source location, an inspector that prints a value, a scope
interface, and a conservative decoder (mask, shift, base) for its value
encoding. A callback that is NULL means the engine has nothing to say, and the
reader falls back (hexadecimal for an uninspected value). Fields that later
stories need are trailing, and the descriptor states its own `size`, so one
written before they existed has them absent. They were not in the struct until a story read them, because a field
with no reader is a promise nobody has tested; root enumeration and unwinding
are in it now (part 2), and deoptimization is not: the stack-map and deopt
format is a table in `a/codemeta.h`, not a descriptor field.

**One abstract frame, one walk (AD-18, AD-20).** `grcore_frame_walk_*` yields
a `GRCORE_AbstractFrame`: context, engine, descriptor, poll identity, the
location the descriptor gives that identity, slot count and depth. Slots,
scopes and variables are read through accessors that ask the descriptor, so the
debugger, the collector, the frame-level differential and the recorder all read
one thing. Reading is two-tier: the engine that owns the running context uses
the stack accessors in any state; every other consumer uses the walk, which is
refused unless the context is at-poll or paused and the caller holds it. The
accessors repeat the check, but an abstract frame is valid only until the
context next runs; after that, results are unspecified.

**The poll names where it is (AD-18).** `grcore_stack_poll(context, function,
offset)` records the identity in the top frame and polls. The descriptor's
`locate` is called only when a request is pending, so the fast path is
`grcore_poll`'s own load and branch plus a keyed lookup and two stores. With no
frame it polls as `grcore_poll` does, with the location `{NULL, 0}` and no
identity. An engine records the call-site identity on a caller's frame with
`grcore_stack_set_identity` before it pushes the callee, so a walk can say where
each outer frame is.
The guest frame also keeps the engine-local function number used to pair it
with compiled metadata. That number is distinct from the 64-bit poll identity:
an engine may namespace poll identities while keeping guest function numbers
32-bit. `grcore_stack_set_identity` defaults the pairing number to the low 32
bits for existing engines; engines with a different numbering scheme set it
explicitly with `grcore_stack_set_guest_function`.

**Inside a host callback the site is longer (AD-18, AD-23).** One bytecode
operation can call several host callbacks (a reflected operator's left and
right operand, each `next` of an iteration), and a callback can poll many
times through its call object, so (function, offset) alone names many polls.
The frame therefore also records the dispatch step (which callback of the
operation, from 0, in the language reference's order) and the callback poll
index (which poll of that callback, from 0, restarting when its continuation
resumes). An engine says when a callback begins (`grcore_stack_callback_begin`,
again at each resume) and ends; the native poll, `grcore_runtime_poll`, counts
on the innermost frame through a hook the guest stack installs in the context
(B does not know A's frames). The two are read as a `GRCORE_CallbackPosition`
beside the identity, not as members of `GRCORE_PollIdentity`, because that
struct is written positionally across the stack and a new member would make
every such initialiser incomplete. A frame that records another position has
left the callback, so a step can never be read against an operation it does
not belong to; one that polls again at the same position keeps it, which is
what a retried step needs. The snapshot carries the callback state with the
header, and a restore refuses a header whose state is inconsistent.

**A host callback that needs guest code leaves a record, not a C frame (AD-23,
AD-17).** A callback (a native, or a type's operation) that wants a guest
function called does not call it from C: it returns `PENDING` to its engine,
naming the call, a continuation to run with the result, and the values the
continuation needs. The engine asks core to keep that as a record
(`grcore_continuation_push`) and runs the callee in an ordinary guest frame
above it. No host C frame is live meanwhile, so a pause, a resume on another
thread, a snapshot and a limit unwind cross the record as they cross any
frame. The record is a frame of a second kind, `GRCORE_FRAME_BOUNDARY`, named
by the header's last word; an engine's own frames are `GRCORE_FRAME_GUEST`.
There is no third kind, and a restore refuses a kind it does not know. A
record's slots are fixed: the format version, the callback's registered id,
the continuation index, the dispatch step, the callee's status (running,
returned, raised), the count of saved values, the delivered value, then the
saved values. The last two are references and the rest are raw. Core reads a record by that layout
everywhere a frame's slots are read (roots, the snapshot, `grcore_frame_slot`)
and never calls the engine's descriptor hooks (`slot_kind`, `roots`, `unwind`,
scopes) for one. Its position is the operation it continues, fixed at its
push: the slot and identity setters refuse a record, and a poll with a record
on top does not move it. The callee's result is delivered once, at the top;
`grcore_continuation_resume` pops the record and restarts the callback poll
index of the frame below, which then names the continuation it runs: a callback
position carries `continuation`, 0 in the callback's own body and c + 1 in its
continuation c, so poll k before the `PENDING` return and poll k in the
continuation are different sites, which a recorder, a breakpoint at a poll and
a count of host hooks per operation all need (an amendment to AD-18's poll
identity). A limit unwind pops a record and runs no
continuation. Records of a chain (a callee with no guest frame that itself
returns `PENDING`) stack, innermost on top. A heap object chained from the
execution, as a first engine kept it, was rejected: a frame needs no heap
allocation at `PENDING`, is found by the walk that finds every other position,
and is popped by the same unwind, and a record never has to outlive the frame
it continues. The stack snapshot's blob is `RGSTK004`, and a restore checks a
record's version, status and count, and that its header's position is the
one its slots name.

An engine whose return path takes a record uses `grcore_continuation_finish`,
which delivers, reads the record with its values, and resumes in one checked
call; `grcore_stack_guest_frame` answers the innermost frame that is no record.

**A rebuilt frame finishes its step from a record (RC-43).** When compiled
code leaves for the interpreter in the middle of an operation (a forced exit
after a getter it called returned), the half of the step already run must not
run again. The rebuilt frame names the step and the value to finish it with
by a continuation record whose callback id is
`GRCORE_CONTINUATION_STEP_FINISH`, pushed already delivered by
`grcore_continuation_push_delivered`. The interpreter resumes it as it resumes
a callback's record, but the frame below leaves any callback instead of
entering a continuation, and the engine runs the step's finish once with the
value (raising it at the operation when it was raised). The record is data on
the guest stack like any other, so a pause, a migration, a snapshot or a
limit unwind between the rebuild and the finish needs nothing new. A
step-finish record's header is outside any callback (its step is in slot 3),
and a restore checks it by that shape.

**Rejected: a second structure for the delivery.** Everything the finish
needs (step, outcome, value, saved values) is already a record's, and a
record already crosses every boundary. A second structure would be a second
protocol for the same resume.

**A callback asks for guest code through a request core holds (AD-23,
AD-28).** A callback calls `grcore_call_request` (the callee as a value of the
engine that runs it, which may be another engine of the context, its
arguments, the callback id, the continuation index and the saved values) and
returns its engine's `PENDING` status. The engine that called it takes the
request with the callback's step (`grcore_call_request_take`): core pushes the
continuation record and hands back the arguments, and the engine pushes the
callee's frame. Because core holds the request, an interpreter and a compiled
native-call site find it the same way, and one engine's callback can call
another engine's function. A request lives only until the take or a drop (a
callback that returned anything but `PENDING`): its words are roots in their
own engines' encodings until then, a snapshot with one made is refused, and an
unwind drops it. A request kept in the engine's own state was rejected: each
engine would have a different one, and a compiled call site, which knows no
engine's state, could not take it.

Alternatives considered and rejected:

- **Frame pointers instead of offsets.** A pointer into a buffer that grows is
  a dangling pointer in waiting, and AD-17 forbids raw pointers across a GC
  point. Offsets are the only link that survives a copy, and they leave option
  (c) open.
- **`realloc` for growth.** See above: it hides the very bug the offsets exist
  to prevent.
- **One descriptor callback per consumer** (one for the collector, one for the
  debugger, one for the differential). It would make the descriptor grow with
  every consumer. One abstract frame with a few reads serves all of them, and a
  new consumer needs no new callback.
- **Engine-specific frame readers.** Then every consumer would know every
  engine, which is the coupling AD-18 exists to prevent: the second engine
  would have to be taught to each of them.
- **The stack as a field of the context.** B would have to name A's type, and
  B's headers would include A's. A keyed slot costs a linear lookup on a cold
  path and keeps the direction one way, which the direction gate enforces.
- **A heap-allocated frame per call.** An allocation per call, a free per
  return, a pointer per link, and frames scattered where a walk and a copy
  would have to chase them. A contiguous buffer is cache-friendly, is freed
  with one call, and is what a native segment would also be.

## A, part 2: activation records, root sources, the unwinder and budget scopes

The second half of A adds three headers under `a/` (`activation.h`, `unwind.h`
and `budget_scope.h`, all `free`) and one under `b/` (`roots.h`, `stable`), and
adds to `budget.h` and `poll.h`. Before this nothing recorded how control
crossed between host, interpreter, JIT and C; nothing let a collector find a
context's roots; nothing took the stack apart when a run ended early; and fuel
was one flat budget, so a runaway template call could not be stopped at its own
boundary (AD-5, AD-17, AD-18, AD-21).

**Activation records (AD-17).** Every crossing records a record on the stack's
array, entered and left in strict LIFO order: HOST, INTERPRETER, JIT, NATIVE and
REENTRY. A record is named by a serial that is never reused, so a stale or
forged reference is refused where a stale frame offset could name a later
frame. It holds counts and a segment, never an address into the guest stack, so
growth cannot invalidate it. A JIT, NATIVE or REENTRY record enters the native
depth budget and its leave gives it back (AD-21); HOST and INTERPRETER do not,
because an interpreter makes no C call to enter a guest frame (AD-8). A leave
is refused unless the stack is back at the frame count the record began with
and no scope opened inside it is still open, so the two LIFO disciplines
cannot cross. A record stays open across a pause, which is what lets a
context paused inside nested scopes and activations migrate and resume.

**A cheaper activation record (spec-template-compiled, story 4c).** Every
call of compiled code from an interpreter enters and leaves a JIT record, so a
short compiled function pays both on every call: lang-tang's template rows
measured `grcore_activation_enter` at 231 instructions and
`grcore_activation_leave` at 220 a call (callgrind, lang-tang `5e43ae1`), more
than the compiled body saved. What the record guarantees is unchanged (the
checks above, the order of the refusals, the native depth, the walk cell, the
release of retired code); four things it did on the way were not needed:

- *The owner check was a chain of calls ending in `__tls_get_addr`.* The
  calling thread's id is now a file-scope `_Thread_local`
  (`grcore_thread_self`) read by an inline `grcore_context_owned_inline` in
  `context_internal.h`, which `grcore_stack_owned` and
  `grcore_context_is_owner` share. Every guarded stack call makes this check,
  so it is paid many times in each call of compiled code, not twice. The
  check no longer gives a thread its id: a thread with none (zero) owns
  nothing, because a released context's owner is zero and every owner was set
  from an id that was given out; and the counter skips zero when it wraps (a
  32-bit build after 2^32 threads, which no test can reach), so zero is never
  an id. The variable keeps the default TLS model, which a library that may be
  loaded by `dlopen` must keep, and is compiled with TLS descriptors (below).
- *The array was "reserved" by a call on every entry.* The test that it is
  full is made inline, and the reserve is called only to grow it.
- *The native depth went through `grcore_context_enter_depth` and its argument
  checks.* The step itself (`grcore_context_depth_step_in` and `_out`, static
  inline in `context_internal.h`) is what both the record and the public call
  use, so the limit is decided in one place. The limit was still read through
  `grcore_options_get_native_depth`, out of line, because the options are B's
  opaque object (4 instructions a call in the getter, and a call and return);
  the second pass below copies it into the context. The nesting count is still the public
  `grcore_context_nested_enter` and `_leave`: only a nested record (a
  re-entry, a nested interpreter or native record) calls them, and a JIT
  record from the interpreter is not one. The leave's result is ignored, as
  before: it refuses only a non-owner (every caller of the record's drop
  checked ownership) or a count of zero (this record counted one).
- *Leaving the last JIT record compacted the code registry every time.*
  `grcore_registry_release_retired` walked every registered range even with
  nothing retired, so the cost of every call grew with the number of compiled
  functions. It now returns at once when nothing is retired. That trusts the
  counters `retired_entries` and `retired_nodes`, so the Registry tests check
  them against the flagged entries and the list after every step
  (`grcore_registry_counts_agree`, a walk for the tests only). The record is
  also read in place on the way out rather than copied, and every member is
  written on the way in, whatever the slot held before: not `rebuilt` (whose
  leave would otherwise accept frames left on the stack), and no boundary flag
  (whose leave would otherwise take a live resumable boundary's count, or a
  native record's upgrade). This pass did it with one compound literal; the
  second pass writes the members by name (below).

**The thread-local and `dlopen`.** A first version gave the id the
initial-exec model, which costs one load. That was wrong for this library: an
initial-exec object claims part of the static TLS block, a `dlopen` of it draws
on glibc's small surplus and fails ("cannot allocate memory in static TLS
block") once that is spent, and musl, bionic and the BSDs have less or none;
hosts load engines as plugins, and defiant-core loads modules with
`gcu_library_open`. What it uses instead is the default (general-dynamic)
model compiled with TLS descriptors: `-mtls-dialect=gnu2` on x86-64 and i386
(both have the dialect), and aarch64 GCC's own default. A read is then an
indirect call of the descriptor's resolver: for a library the loader placed
in static TLS (every library loaded at startup, and a `dlopen`ed one when
surplus is left), `_dl_tlsdesc_return`, two instructions; for one it could
not, the dynamic resolver, as slow as `__tls_get_addr` but correct. The other
targets pay what their TLS costs and the check stays correct there: MinGW's
`_Thread_local` is GCC's emutls, a call of `__emutls_get_address` with a
lookup on each read (and this library is a DLL there, so a static TLS slot
was never available); Mach-O's thread-locals go through a thunk the dynamic
loader sets up (`tlv_get_addr`), a call of a few instructions once the
thread's block exists, and are `dlopen`-safe by design. Two checks hold this:
`make check-tls` (`tools/check-tls.sh`) reads the built library with
`readelf` and fails on `STATIC_TLS` or an initial-exec relocation, and on
x86-64, i386 and aarch64 on a thread-local reached without descriptors;
`check-gates` builds a descriptor control and an initial-exec, a traditional
dialect and a TLS-free object to show it fails on each. And `make
check-dlopen` runs a probe that is not linked against the library: it
`dlopen`s it and, through `dlsym`, enters and leaves records on its own thread
and on a new one (which must also be refused the first thread's stack); then,
with the library closed, it `dlopen`s a small module linked against it (the
way a host loads an engine) and has the module do the same; and it runs again
with `GLIBC_TUNABLES=glibc.rtld.optional_static_tls=0`, so the id is reached
through the dynamic resolver.

Each piece was seen to fail on a planted defect, by hand, with the tree
restored and the test passing again afterwards: the owner check without its
zero test (`Activation.AThreadThatHasNeverAskedForAnIdOwnsNoReleasedContext`
lets the never-asked thread in, and
`Activation.AThreadWhoseOnlyCallIsAnOwnerQueryIsNotTheOwner` hears yes); the
release's early return blind to retired ranges, and separately to retired
slot references (`Registry.SharedRegistrationRetiresOnlyAfterLastReleaseUnderJit`,
`Retire.ASlotClearedUnderALiveJitRecordIsReleasedWhenTheLastOneLeavesAndNotBefore`);
a range retired without being counted
(`Retire.TheRetiredCountersAgreeWithWhatIsRetiredAtEveryStep`); the array
grown one record late (`ManyRecordsGrowTheArrayAndKeepTheirContents`
crashes); a new record that keeps the slot's compiled frame
(`ARecordEnteredWhereAnotherWasLeftStartsWithNothingOfIt`), its `rebuilt`
flag (`ChainRebuild.ARecordEnteredWhereARebuiltOneWasLeftKeepsTheStrictRule`)
or its boundary flags
(`ARecordEnteredWhereAResumableBoundaryWasLeftLeavesTheBoundaryCountAlone`);
the shared depth step admitting one past its limit; a leave that keeps its
native depth; and, for `check-tls`, the id declared initial-exec and the
`-mtls-dialect=gnu2` line removed from the Makefile. The positive side of the
zero test is `Activation.AFreshThreadThatAcquiresAReleasedContextOwnsItAndMayEnter`.

Measured by callgrind (instructions, deterministic, host Debian GCC 14.2
`-O2`, not the gcc16 image, whose figures belong to story 5's round): the
bench's `--smoke` run of 100,000 pairs, `--toggle-collect` on the case.
runtime-core's bench links the library statically, where the linker relaxes
any TLS access to one load, so these figures show the record and not the TLS
model:

| Case (host GCC 14.2) | Before (`170daf8`) | After (`5766df9`) |
| --- | --- | --- |
| `activation` (NATIVE, a C segment) | 352 | 256 |
| `activation-jit` (JIT, no segment, eight ranges registered) | 618 | 282 |
| `activation-jit-retire` (the same, a range retired every 64 pairs) | 633 | 301 |

`activation-jit` is the case an engine's entry to compiled code is; the eight
registered ranges are what made its old figure larger than `activation`'s,
through the compaction. `activation-jit-retire` takes the release's slow path
one pair in 64 (the unregister and register again are inside its figure).

Through the shared library, where the TLS model shows: lang-tang `5e43ae1`'s
bench rows (`--smoke --only <row>`, `--smc-check=all-non-file`,
`--toggle-collect` on the case function, instructions per template call,
setup included). The middle column is the initial-exec version (`c1bd859`),
kept to show what the descriptors cost against it:

| lang-tang row (host GCC 14.2) | Before (`170daf8`) | `c1bd859` (initial-exec, withdrawn) | After (`5766df9`, descriptors) |
| --- | --- | --- | --- |
| steady-template-interpreted-warm-call | 7,746 | 7,223 | 7,317 |
| steady-template-compiled-warm-call | 8,367 | 7,749 | 7,845 |
| steady-template-rows-interpreted-per-row | 27,571 | 26,054 | 26,394 |
| steady-template-rows-compiled-per-row | 28,215 | 26,988 | 27,286 |

In the compiled warm row the entry to compiled code paid 231 and 220 for the
record before, and 140 and 135 after; `__tls_get_addr` (about 243 a call
across every owner check) is replaced by `_dl_tlsdesc_return` (two
instructions, about 44 a call with its call). The interpreted rows gain too,
because every guarded call of the stack makes the same owner check.

Rejected: *initial-exec TLS* (above); *a separate entry for JIT records*
(`grcore_activation_enter_jit`, taking no kind, segment or nesting), a public
API change for a saving the general entry gets by making its common steps
cheap; *caching the owner in the stack* (the stack is reachable from any
thread, and the check is what refuses the wrong one); and *the thread pointer
as the thread's id* (a load, and no TLS at all, but a thread pointer is reused
after its thread ends, so a context owned by a dead thread would pass the
check from a new one: ids are never reused for exactly that reason).

**A second pass (spec-template-compiled, story 4f).** After the first pass a
JIT record still cost about 249 instructions a call in lang-tang's compiled
warm template row (`_dl_tlsdesc_return` aside), more than the 152 by which
that row was slower than the interpreted one. Counted function by function
and line by line, most of it was calls and the registers they made the
entry keep, not checks. The contract is the same: every check and refusal of
`activation.h` in the same order (owner, arguments, growth, depth, nesting),
the walk cell absorbed and cleared, the frame floor of a rebuilt record, scope
ordering, the boundary and resumable counts, and retired code released when
the last JIT record goes. What changed, with what each saved a call in that
row:

- *The owner check is inline in the entry and the leave* (`stack_owned` in
  `activation.c`, the same predicate as `grcore_stack_owned`, built on the same
  `grcore_context_owned_inline`): the two calls of `grcore_stack_owned` were
  about 29 instructions a call between them.
- *The leave drops the record inline.* `grcore_activation_drop_top` and the
  leave share a static inline `drop_record`, so the leave no longer calls a
  function that checks again what it has just checked (`drop_top` was 48, the
  leave grew by 26). What only a nested record undoes (the nesting count, the
  native-stack limit, a boundary's counts) is out of line (`drop_rare`),
  behind one test of the four flags, which GCC folds into one masked load.
  Every one of the four is set only on a nested record today, so a plant that
  drops `set_limit` or `boundary_upgraded_native` from that test is not seen
  (the `nested` flag still takes the branch); the test names all four so that
  it does not rest on that.
- *Nothing retired, no call.* The release's early return is a static inline
  predicate, `grcore_registry_holds_retired` in `guest_internal.h` (beside the
  registry struct, which moved there from `registry.c` for it), that the leave
  and the release both use: the call that returned at once was 20.
- *The common entry is its own path.* An entry that is not nested (a re-entry
  always is) into an array with room, which is every call of compiled code
  from an interpreter, takes the native depth and pushes the record; growth,
  the nesting count and a re-entry's native-stack limit are in
  `enter_general`, out of line, which does every step in the old order and
  ends in the same `push_record`. The entry keeps two registers where it kept
  six, and the walk cell is tested inline and moved only when compiled code
  left something in it (`absorb_cell`, shared with
  `grcore_activation_absorb_cell`). With the members written by name
  (below), the entry went from 102 to 70 with its inline parts, and the call
  of `absorb_cell` (6) is gone.
- *Members written by name.* The compound literal zeroed all 104 bytes of the
  record with `rep stos`, thirteen counted instructions and a slow start on
  real hardware. The entry now writes every member a record has, and the
  four only a boundary has (its caller, its instance, its foreign exception)
  are written by `grcore_boundary_enter`, which is the only reader's
  precondition: `grcore_boundary_active_instance` and
  `grcore_boundary_get_foreign_exception` read them only on a record whose
  `boundary` flag is set.
- *The depth limits are in the context.* `depth_limit[]` is copied from the
  options when the context is made (the options are its own copy and never
  change, as `fuel_limit` already was), and `grcore_context_depth_step_in`
  reads it: the native getter's 4 and its call in the record, and in both
  tiers the guest getter's call at every guest frame
  (`grcore_context_enter_depth`, 18 instructions a template call).

Planted by hand, each seen to fail and its control to pass: the common path taken by a nested entry (`AReentryIsAlwaysNested...`,
`NativeStackBytes.AReentryFindsTheRunsLimit...`); taken by an entry into a full
array (`ManyRecordsGrowTheArray...` crashes); the general path entering every
record as nested (`ARecordThatGrowsTheArrayIsEnteredAsAskedNotAsNested`, new);
the native depth skipped on the common path, and kept by the leave; the entry
not moving the walk cell, and the leave not clearing it (`WalkCell.*`); the
entry keeping the slot's compiled frame, `rebuilt`, resumable or upgrade flag
(the first pass's slot tests); the boundary entry keeping the slot's foreign
exception (`ABoundaryEnteredWhereAnotherWithAForeignExceptionWasLeftHasNone`,
new); the drop's test blind to `nested`; `drop_rare` keeping the native-stack
limit or the native record's upgrade; the retired test blind to ranges and,
separately, to slot code (`Registry.*`, `Retire.*`, `EntrySlot.*`); and the
guest limit copied from the native option (`Depth.EnteringPastTheBudget...`).

Callgrind as above (host GCC 14.2, the bench linked statically, per pair, the
bench's loop of 18 included):

| Case (host GCC 14.2) | First pass (`5766df9`) | Second pass |
| --- | --- | --- |
| `activation` (NATIVE, a C segment) | 256 | 154 |
| `activation-jit` (JIT, no segment, eight ranges registered) | 282 | 160 |
| `activation-jit-retire` (a range retired every 64 pairs) | 301 | 179 |

And through the shared library: lang-tang `b0c985f`'s bench built by GCC 16.2.0
in the build image, its dependencies by the host's GCC 14.2, `--smc-check=all
--toggle-collect` on the case function, instructions per template call (4,802
a case). The record alone in the compiled warm row went from about 249 to 135
(the entry 70, the leave 65):

| lang-tang row | Before | After | Change |
| --- | --- | --- | --- |
| steady-template-interpreted-warm-call | 7,015 | 6,996 | -18 |
| steady-template-compiled-warm-call | 7,167 | 7,035 | -132 |
| steady-template-rows-interpreted-per-row | 25,628 | 25,506 | -122 |
| steady-template-rows-compiled-per-row | 24,961 | 24,693 | -267 |

The compiled warm call is now 39 instructions a call above the interpreted one
(it was 152). What is left of the record is its contract: the owner check
twice (each a descriptor call), the argument checks, the depth step and its
return, the serial, the record's members, the leave's order and frame checks
and the scope check.

**The nesting count, and why it lives in B (AD-5).** An ordinary nested
activation (a REENTRY always, an INTERPRETER when the caller says so) cannot pause to the
host, because there is a C frame of the host's, or of an opaque function's,
above `run`. B owns the poll, so B owns the count: `grcore_context_nested_enter`
and `leave`, called by A's records. While it is above zero the poll treats
`allow_pause` as false, so a pause verdict at a guest poll becomes a limit
unwind and the keys that asked for the pause stay readable (a runtime poll
there defers the pause like any other, and the guest poll that takes it
unwinds). Terminate needed no change: it is an unwind vote that stays pending
until the outermost `run` returns, so the nested poll unwinds, and so does the
outer one after the nested unwind and its leave. Nothing evaluates while
paused and no YIELD run is made yet (those are later stories); the count and
the rule are here so they will have somewhere to stand.

**Asking whether a pause is possible.** A YIELD handler that votes a pause only
to give the host a look (the debugger) must not vote one the poll will refuse:
core turns a refused pause into a limit unwind, which would end the program the
handler meant only to inspect. A nested activation refuses, and the runtime
poll defers, and the handler cannot see either from its arguments, so
`grcore_pollcall_pause_allowed` reports what the poll already decided. It is a
read of one flag in the poll's record and changes no behaviour.

**Root sources (AD-11, AD-18).** B holds a table of `(source, value)` pairs and
a function that asks each in turn. A source reports two things as plain data: a
pointer to a 64-bit value slot (a visitor may write through it, which is how a
moving collector will update a slot in place) and a conservative range
(`lo`, `hi`, `mask`, `shift`, `base`). `gc` reaches them only through B's types
(AD-2). A's source is registered with B by the first engine registration, before
the keyed registration of the stack, and removed again if that fails, so a
refusal leaves no source pointing at a freed stack. It reports every VALUE slot
of every frame, innermost frame first, then calls the frame's engine `roots`
hook for what a slot kind cannot say (an open upvalue, a value held in a side
table), then one range for each activation that recorded a C segment, with its
engine's decoder; engine zero has none, and its words are read as the
addresses they are. JIT frames are not scanned conservatively and a record
without a segment contributes nothing (AD-17).

`grcore_context_root_source(index)` reads one entry of that table, because the
all-at-once enumeration hands every root to one visitor and cannot say which
source a root came from. A consumer that must say so (the heap's retention
query names the source and a slot's ordinal in its enumeration) calls the
source's own `enumerate` with a visitor of its own, which is what the
enumeration does for each entry. It adds no new way to reach a root.

**The seed sequence (AD-25).** Nothing in the stack is seeded from a clock, and
there is no entropy callback. A group holds one master seed, drawn from
operating-system entropy when the group is made (`getrandom`, then the urandom
device; `rand_s` on Windows) or supplied by the host before the first context
exists, so a failing run can be reproduced. Each context takes the next draw of
the group's sequence when it is made, by splitmix64: draw k is the output of
the standard generator started at the master after k advances, taken with one
atomic increment, so the same master and the same creation order give the same
context seeds on every target. A context's own draws are a pure function of its
seed and an index (`grcore_context_seed_draw`), so an engine derives its hash
seed (draw 0) and any generators it needs without state of its own, and a
snapshot that keeps the seed keeps every draw. The master cannot change once a
context has taken a draw, and destroying a context does not give its draw back.
Rejected: a seed read from a clock (an irreproducible run), an entropy callback
(a second way to be irreproducible), and a draw state inside the context (it
would have to be snapshotted and kept in step with the engine's use).

**A codec per source.** A precise slot is one 64-bit word, and whether it names
an object, and which one, depends on the value encoding of the engine that wrote
it. Engines that trust each other share one heap (AD-10), so the encoding cannot
be a property of the heap or of the context: a source states its own. The last
member of `GRCORE_RootSource` is a pointer to a `GRCORE_ValueCodec` (a tag mask
and value, an address mask, a shift and a base: a word is a reference if and only
if `(word & tag_mask) == tag_value`, and then names
`((word & mask) >> shift) + base`). A collector decodes the precise slots a
source reports with that codec, and rewrites them with it when it moves an
object. A source with no codec, and a source compiled before the member existed
(its `size` ends first, and the bytes after it are not read), is decoded by the
collector's default. The codec is checked when the source is added, because a
shift of 64 or more or a tag value outside its mask would make every decode
undefined, and a refusal there leaves the table unchanged. It is data and not a
callback so that the collector's inner loop makes no indirect call per slot.
`GRCORE_ConservativeRange` keeps carrying its own mask, shift and base and has
no tag test, since a stack word that fails one is not known to be an integer.

**A codec per slot of the core's own sources.** The guest stack is one source
and holds frames of every engine, so a codec on the source cannot describe it.
An engine states its codec on its descriptor (`GRCORE_EngineDescriptor.codec`),
and during an enumeration the context holds the codec in force
(`grcore_context_set_root_codec`), which a source sets before it reports a slot
and puts back afterwards. A collector decodes a precise slot by that codec,
else the source's, else its default. The guest stack's source sets it for each
frame's VALUE slots, compiled stack-map slots and `roots` hook; the
deoptimization reservation keeps the codec beside each converted value, since
one rebuild spans engines; the cross-heap handle table keeps the codec an entry
was pinned with (`grcore_handles_pin_codec`). Rejected: a codec in each frame
header (a cost on every push for a fact that is the engine's), a guest root
source per engine (frames interleave, so each would walk the whole stack and
the order of roots would change), and a third visitor callback
(`GRCORE_RootVisitor` states no size, so an older visitor would be read past
its end).

**The unwinder (AD-5, AD-18).** `grcore_unwind_to_activation` and
`grcore_unwind_all` pop frames innermost first, calling the engine's `unwind`
hook while the frame is still on the stack, leave the deeper activations (which
gives back their native depth and nesting) and close the deeper scopes. They run
no guest code: a limit unwind cannot be caught and runs no `finally`. They edit
data; the C frames above `run` unwind by returning, which is why nothing crosses
a host frame. For the same reason a JIT record the unwinder drops does not release the
code retired while it was open: the compiled frames of that record are still on the
native stack and return into it, so the release waits for `run` or `resume` to return.
`unwind_all` is the end of a run, after an unwind and after a
finish alike, and so it also settles the case story 4 deferred: frames left on
the stack when a run finishes leave a stale used depth for the next run.

**Fuel scopes (AD-21), counted in B.** A scope has an *exclusive* budget: a
charge goes to the innermost scope only, so the parent's clock stops while a
child runs, and every charge also counts against the existing fuel limit, which
is the *inclusive* request ceiling. The poll turns exhaustion into a verdict by
the same FUEL request bit as before; the handler tells the cases apart. When the
ceiling is exhausted, or the scope's policy is PAUSE, the verdict is a pause,
so the host can raise the ceiling or the scope's budget. When only a scope is,
and its policy is UNWIND, the verdict is an unwind with `ERR_LIMIT` and the
`fuel` key as its only voter. The poll records that as a *scoped* unwind, naming
the scope. The engine then unwinds its frames to the scope's boundary and
closes the scope; closing it clears the scoped unwind, so `run` does not hold a
terminal one and a FINISHED return afterwards is legal. An unwind with another
voter (terminate), or a pause refused because the activation is nested, is not
scoped and closing a scope does not clear it. Because the votes are levels, the
ceiling beats the scope: with both exhausted the poll pauses, and once the host
raises the ceiling the next poll finds the scope still exhausted and unwinds.

**Budget scopes in A (AD-21).** B counts; A adds what only A can know: where on
the guest stack and among the activation records the scope began. Open reserves
room for A's record first, then opens B's scope, so the two succeed or fail
together. Close needs the scope innermost, the stack back at its frame count
and no activation opened inside it still open. `grcore_budget_scope_unwind` pops
to the base, leaves the activations opened since, closes the scopes inside it
and then closes the scope. A fuel scope opened straight through B is not A's to
track; closing or unwinding an A scope closes any left open inside it, and
`unwind_all` closes them all.

**Two new trailing fields on the descriptor.** `roots` and `unwind` follow the
decoder. Like the key's `poll` field, a descriptor written before they existed
keeps its meaning (the descriptor's `size` stops before them, and an absent hook
is never called); see "The other caller-filled structs state their size".

**Nothing raw survives (AD-17).** Records and scopes are arrays that grow by
copy through the context's counting allocator, as the stack does, so they are
charged to the context: a growth the memory budget refuses is `ERR_LIMIT`, any
other refusal `ERR_OOM`, and nothing has changed. A hook's abstract frame has
no `location` (a collector calls `roots` on every frame at every collection,
and `locate` is engine code), and a hook must not push, pop or poll.

Alternatives considered and rejected:

- **Scopes counted in A.** B does all the accounting (AD-20), the poll that
  decides is B's, and the ceiling those charges must also count against is
  B's. A would have had to charge B's counter and keep its own, and the two
  could disagree. The scope is B's; only its position is A's.
- **Activation records on the guest stack.** They would be frames, and the
  frame walk, the depth budget and every consumer would have to tell them from
  guest frames. They are not guest frames: JIT and C activations are not on the
  guest stack at all, and a record must be able to outlive the frames above it.
  A separate array, with the frame count as a field, keeps both simple.
- **A root-source key instead of a registry.** A key finds one slot of one
  kind, and the collector would have had to know every library's key to find
  the roots, which is the knowledge AD-2 forbids. A table of sources is one
  call the collector makes whatever is registered.
- **A new request kind for scope exhaustion.** The FUEL bit already means "fuel
  needs a verdict", and a new kind would change the core kind count, the
  fast-path word and every existing test. The cost of reusing the bit is that
  the `fuel` key reports both a ceiling and a scope, which is accurate: it is
  fuel either way.
- **Unwinding by `longjmp`.** It would cross host C frames (AD-13), skip any
  cleanup between, and pin the thread. The unwinder edits data and the C frames
  return.
- **Having `run` unwind to the scope's boundary.** Only the engine knows its
  frames and what its caller does about a failed call (a limit-error value, an
  error-list entry), so the engine unwinds and `run` learns it is over when the
  scope closes.

## A, part 3: the code-metadata format and the JIT layout descriptor

The first JIT (`runtime-jit`) emits against formats that live here, so the
reader of a compiled frame (the collector's root source, a pause-time rebuild)
exists before any one writer does (AD-14, AD-17). Both headers are `free`.

**`a/codemeta.h`: stack maps and deopt records.** A *site* is a place in the
emitted code, named by a code offset that is the return address of a call or
of a poll's slow call, and the start of the exit stub of a guard. It is one
of five GC-point kinds (AD-17: poll, allocation slow path, call out of guest
code, frame push, nested entry) or a guard. A site carries the poll identity
`(function, offset)` of AD-18, the stack map (the live references as
frame-slot locations with their slot kind), derived pointers as `(slot, base
slot, delta)` triples (AD-12), and the deopt frame state: one location per
interpreter slot, a frame slot, a 64-bit constant or dead. The format says
*frame base*, never a register: the x86-64 baseline's is `rbp` and the arm64
baseline's is `x29` (the table is the same for both, byte for byte), and a
backend that keeps its frame elsewhere fills the same table. The frame lies below the
base, a slot is named by the byte offset of its lowest byte (`-8`, `-16`,
...), and a table's `frame_bytes` bounds them. A table is immutable and owned
by its builder; `grcore_codemeta_validate` is the one parser of it. It checks
the version, offsets (strictly increasing, inside the code), slot alignment
and range, that a derived pointer's base is one of the site's live references,
and that two sites of one function agree on the interpreter slot count, and it
reads nothing outside the table. Its cost is sites times distinct function
identities (the identity check scans earlier sites rather than allocate); the
tables a code generator makes name one function. `grcore_codemeta_find` is a
binary search for a site at exactly one offset. The descriptor in `engine.h`
still has no deoptimization field: the metadata is a table the engine hands to
whoever reads it, not a hook, and the reader is `a/deopt.h`.

**`a/layout.h`: what emitted code may know about a context.** Compiled code is
shared between contexts and reaches state through a context register (AD-22),
so the offsets it may bake in must be stated, not inferred from a shared
header (AD-19). `grcore_jit_layout` returns a static struct with one entry:
the byte offset and width of the request word the poll's fast path loads, and
the rule that non-zero means slow. It is computed in `src/b/` from the real
`offsetof`, and a test reads the word through the offset on a live context.
There is no keyed-slot offset, on purpose: keyed state is found by key. A code
generator reads the descriptor when it compiles and stores the offset it used,
so code is valid for exactly the build that produced it.

**`a/code.h`: reference-counted compiled code.** AD-13 says the core owns the
count of compiled code, and AD-22 says compiled code is shared between
contexts, so a retain and a release can race on one handle from two threads.
`GRCORE_Code` is an opaque handle over a payload the code generator gives it
and a release function; creation sets the count to one, `retain` is a relaxed
increment and the `release` that reaches zero is acquire-release, so the thread
that frees the payload sees every write the other holders made to it (the same
discipline as `GRCORE_Port`). The count is the one place the library lets two
threads touch an object without an owner, which is why the header says so.
The handle copies the allocator it was created with, so the caller's
allocator pointer need not outlive it. The rejected alternative is a count
inside the code generator's own object: every generator would write the same
atomic, and an engine that holds code from two generators would have two
counting disciplines.

**`a/deopt.h`: reading and writing a native frame by its metadata.** The
frame-state half of a site says where each interpreter slot can be read, and
`grcore_deopt_read` is the one function that does it: for a frame slot the word
at `frame_base + offset`, for a constant the immediate, for a dead slot zero.
`grcore_deopt_write_back` is its inverse for the reference slots only: it stores
into a frame word named by a `FRAME_SLOT` location of kind `VALUE` and leaves raw
words, constants, dead slots and every unnamed word alone. The pair exists so
that an engine's poll can make the interpreter's own frame current from a
compiled one (and the debugger and collector then see an ordinary frame),
and then let a collector that updated a reference in that frame in place be
honoured by the compiled code that continues. They are pure and trust a table
that passed `grcore_codemeta_validate`. The rejected alternative is leaving the
reader to each code generator or engine: the format is the core's (AD-14), and
a reader written beside each writer is how a writer and a reader come to agree
only with each other.

**Representation-tagged frame state (AD-27, CAP-9 of the calls spec).**
A frame-state location carries a representation after its three older members:
`BITS` (zero), `I32`, `I64`, `F32` or `F64` (`GRCORE_Representation`, declared
in `a/engine.h` because the descriptor's callbacks take it, and used by
`a/codemeta.h`). Zero is `BITS`, so a location a producer built from before the
field existed, or zero-initialised, means "copy the word verbatim", which is what
pc, sp and fuel always meant; every existing producer and consumer therefore
behaves as it did. A representation is never a new `GRCORE_SlotKind`: whether a
word is a reference is the collector's question and is answered by the slot
kind alone, and a raw `I32` must never be answerable as "a reference" by any
reader of that enum. The validator refuses a representation out of range, a
converting one on a `VALUE` location (a raw value is not a reference), on a
`DEAD` location (nothing to convert) and in a stack map (a raw value never
appears there as a reference), and `grcore_codemeta_validate_at` says which
site and which entry. The format version stays 1, by decision: the library is
unreleased, so no table outside the tree exists to misread, and every producer
in the tree was updated with the struct, which grew at its end.

The engine descriptor gains `convert` and `reverse` at its end, read only where
`size` covers them (an older descriptor reads as having neither, so it converts
nothing and binds only `BITS` code). `grcore_deopt_bind` is the binding check:
code with a converting location is refused with `GRCORE_ERR_UNSUPPORTED`, the
reason naming the representation, unless both callbacks exist. A missing
conversion is an error and never a default, because the plausible default (copy
the bits) is exactly a raw word reaching a slot the engine reads as a value.
Reading shows a raw slot with its representation (`grcore_deopt_read_tagged`)
and converts nothing, so inspection, DECIDE and OBSERVE handlers never cause a
conversion.

A rebuild (`grcore_deopt_rebuild`) is two-phase and draws on a reservation
(`grcore_deopt_reserve`) taken when compiled code is entered, sized by the
compiler for the most converting locations live at any site. It reads every
non-converting word and writes null into every converting slot; converts each
raw value, through `convert`, into a cell of the reservation, which is
registered as a root source so a collection sees it; and only then copies the
cells into the slots. Every refusal (a short reservation, a missing callback, a
wrong count) happens before the first write, so after that the rebuild cannot
fail, allocates nothing and does not collect, and a collector sees at any
moment null or a converted value, never a raw word and never a half-written
frame. Write-back (`grcore_deopt_write_back_checked`) installs each converting
slot through `reverse`, which is the engine's type test: being representable
is not enough (an integer slot does not accept a float whose bits would read as
one). All values are tested before any word is written, and a value that fails
leaves the frame untouched and reports `GRCORE_DEOPT_EXIT_AT_SITE`, which the
engine maps to its existing exit-at-this-site path. The old
`grcore_deopt_write_back` is unchanged (reference slots only). A reservation must be released
(`grcore_deopt_release`, owner thread only) before its context is destroyed:
destruction frees the root-source table but cannot know the reservation. The
rebuilt `slots` are the guest frame's own array, which the collector already
scans; the reservation holds a value only while it is converted.

Rejected: a representation as another `GRCORE_SlotKind` (the collector's enum
would then carry cases it must never act on); converting at every poll (a poll
with nothing pending would pay for values nobody reads); a default conversion
that copies the bits (above); allocating the converted values from the engine's
heap during the rebuild (a rebuild could then fail or collect, with the frame
half raw); and bumping the format version (nothing outside the tree to protect,
and the version tests would then measure nothing).

**The decision, and the three alternatives that were refused (AD-27).** The decision: a float (or a raw 32-bit integer) lives
in compiled code as the raw value it is, the frame state says so with a
representation, and it is turned into the engine's own value only when a frame is
rebuilt, by a conversion that cannot fail and cannot collect. Compiled code never
allocates. The format, the representation tag, the checked binding, the reservation
and the two-phase rebuild are this library's part and are above; the IR types, the
`F64` temporaries and the helper ABI are `runtime-jit`'s ("Floats and division
across the three backends"), and the engine's kinds, the pool, the merge rule and
the exits that remain are `lang-tang`'s ("Floats, measured", "The exits that
remain, and why"). The alternatives the older paragraphs above do not already
record:

- *In-word doubles (NaN-boxing, or a double with a low-bit tag).* The core does not
  choose an engine's value representation, and nothing it could choose here fits
  more than one engine: every Tang pointer is 48 bits and the heap's codec
  describes a low-bit tag and mask, not a NaN pattern, so a double in the value
  word would change the representation of every value in the library for the sake
  of one type; and the lang-wasm engine has no value words at all (its locals are
  typed). A representation per frame-state location lets each engine keep its own
  form outside compiled code, which is the reason the tag exists.
- *Allocation inside compiled code.* An allocating helper for each float operation,
  or a `convert` that allocates under a no-collection flag, cannot be what the
  rebuild uses: an allocation can still fail, and a rebuild that has written one
  slot cannot be allowed to. Calling an allocating helper from the middle of a
  straight-line float body would also make it a GC point, and its stack map would
  have to name a raw value that is live across it, which the format refuses to
  express (a raw value never appears in a stack map; the validator rejects it). The
  reservation and the engine's pool make the allocation happen where it can be
  answered, before compiled code runs.
- *Boxing at every poll.* A poll with nothing pending pays a load, a test and a
  branch and nothing else (AD-4, AD-19). Converting the live raw values at each
  poll would be an allocation for each iteration of every float loop, which is the
  cost the representation exists to remove; conversion happens at a rebuild (a
  pause, an unwind, a slow-path poll that continues, a debugger stop or a guard
  exit) and not before.

### The collector cell and the store and allocation descriptors (`a/collector.h`)

Compiled code is shared between the contexts of a group (AD-22) and stores
references and allocates under whatever collector each context's heap runs.
It cannot bake in the heap's address (code is shared) or find the heap by key
on every store (AD-19 forbids a baked keyed-slot offset, and a lookup per
store is not a barrier anyone can afford). So the context holds one
pointer-wide word, the *collector cell*, at an offset the layout descriptor
reports (`collector_cell_offset`, `collector_cell_bytes`). The attached heap
stores there the address of its *state block*, which does not move for the
life of the heap; compiled code loads the cell through the context register
and reaches every field the descriptors name at an offset from it. The cell
was added after every member whose offset code already bakes in, so none of
those moved. This library stores the word, hands it back, and never reads
through it (AD-1): the state block's layout is the heap's.

The heap describes how to use the state block with two formats, both `free`
and `@boundary engine`:

- A **barrier descriptor**: the mode id and mode version, a store form, a
  weak-read form, elision flags, a scratch-register mask, constants whose
  meaning is the form's, and slow-path entries. The forms are a closed,
  versioned set. Format version 1 has `NONE` (a plain store or load) and
  `CALL` (call the entry, always correct). The production forms (an
  incremental-update or snapshot sequence specified at instruction level)
  join the set with the heap that uses them, with a new format version. The
  elision flags are the only stores a code generator may emit plainly: the
  value is statically not a reference, or the holder was allocated since the
  last GC point. Unset means not sound.
- An **allocation descriptor**: the same pair, a form (`CALL`, or `BUMP`),
  the cursor's and the limit's offsets in the state block, the rounding,
  the largest size the fast path serves, the header words to write (a
  template, plus which word takes the type and which the size), and the
  slow path, which is the heap's allocation entry and a GC point. The memory
  between the cursor and the limit is zero. The heap forces every allocation
  down the slow path by making the limit equal the cursor. That is how
  torture, a deterministic trigger, an allocation hook and a quiet window's
  bound take effect with no test on the fast path.

`grcore_context_set_collector(context, state_block, barrier, alloc)` attaches
(owner only, once, both descriptors checked and agreeing on the pair), and
all NULL detaches. A code generator reads `grcore_context_barrier_descriptor`
and `grcore_context_alloc_descriptor` at compile time. A form it does not know
is never guessed at: it emits `CALL`. It records the descriptors' format
version and pair in the code as a `GRCORE_CollectorStamp`.

**Binding.** Before an engine runs code in a context it calls
`grcore_collector_bind`, which refuses (`ERR_UNSUPPORTED`, naming what
differs) code whose format version, mode id or mode version is not the
attached heap's. Code is shared between contexts whose heaps may differ: one
may have torture or barrier-verify on, under which a heap reports `CALL`.
Anything that changes a form, a constant or an entry a heap reports
therefore changes its mode version, and code compiled against one heap's
descriptors never runs under a heap whose descriptors differ. The heap's
side of that rule, filling the descriptors for each of its modes, is
`runtime-heap`'s. Code that used neither descriptor is stamped
`GRCORE_COLLECTOR_MODE_NONE` and binds to any context, including one with no
collector attached.

`test_collector.cpp` holds a stub code generator that emits a store, a
value-word store, a weak read and an allocation from nothing but the layout
descriptor and a context's descriptors, against a fake heap filled in every
form. It checks:

- the bump form's header, rounding and zeroed memory;
- the fast-path bound;
- the slow path forced by the limit;
- each check's named fault;
- each way a bind is refused.

One further test attaches a cell that names an unmapped address, then runs,
polls, snapshots and destroys the context with the collector still
attached.

**Rejected:** a key lookup per store; an address baked into code; a register
dedicated to the heap in every backend (a register is the code generator's to
spend, and the cell costs one load where it is needed); an inline macro in a
public header (compiled into every consumer, so a barrier change rebuilds the
world); a descriptor that is a small program (more than a closed set needs,
and unverifiable).

## A, part 4: the precise walk of compiled frames (AD-17, AD-28, CAP-2)

Compiled code calling compiled code leaves frames on the native stack that no
guest stack records, and the collector, the debugger and the frame differential
must still see every one of them precisely at every GC point. Before this part
a frame base was a caller-supplied pointer, an activation record held neither
a frame base nor a return address, nothing mapped a return address to compiled
code, and nothing kept code alive while a frame returned into it. The new
headers are `a/registry.h` and `a/compiled.h`; `a/activation.h`, `a/frame.h`
and A's root source gain what they need. All are `free`; the metadata format
version stays 1 and `BITS`-only and interpreter-only behaviour is unchanged
(a record that carries no compiled state is a record that never did).

**The frame layout contract.** The one thing the core trusts about a compiled
frame, for every backend's internal calling convention: the word at the frame's
base holds the caller's frame base, and the word after it the return address
(`rbp` on x86-64, `x29` with the saved link on arm64). The frame lies below its
base, as `a/codemeta.h` already says. A frame is found from a return address
inside registered code; its stack map is `grcore_codemeta_find` at the offset
of that address. A frame's extent, which a conservative scan must leave out, is
from its base less the code's `frame_bytes` up through the two words. Nothing
unwinds natively through a compiled frame, and nothing else about a frame (its
saved registers, its alignment padding) is read.

**The registry** (`a/registry.h`) is per context: a sorted array of
`[start, end)` ranges, each with the engine whose frames the code runs, the
code's counted reference and its table, searched by bisection (O(log n) from a
return address to the code). Distinct ranges do not overlap, and an overlapping
registration is refused with nothing changed. Registering the exact same live
range, code handle, engine and metadata takes another registration ownership.
Each successful registration needs one unregister; the range stays live until
its last owner releases it. The table is validated against the range's size at
registration. It lives with A's guest state, so a context needs an engine
before it can hold code. Only the owner thread writes it; a collector
reads it at a poll on that thread.

**Entry slots.** A slot is one word, `entry`, that compiled code loads to call
a function: the address of its compiled entry, or zero. The slot's memory does
not move until the context is destroyed, so compiled code may embed its address.
Setting a slot takes a counted reference to the code; clearing it zeroes the
word first, so no later call goes through it.

**Code lifetime and the retired list.** The registry and each slot hold a
counted reference. Clearing a slot, replacing its code or unregistering a range
does not release that reference while a compiled frame may return into the code.
An unregister with other registration owners leaves their range live. After
the final unregister, the registry reference moves to the *retired list* if a
compiled frame may still return into it. The list is released when the context
has no open
`GRCORE_ACTIVATION_JIT` record (a counter kept by `grcore_activation_enter` and
the one place a record is dropped, so an unwind releases it too). With none
open the reference is released at once. A retired range is still found by
`grcore_code_lookup` (it says it is retired), because a frame that returns into
it must still be walked, and its addresses are not given to new code until it is
released. Clearing a slot allocates nothing: the node that carries the retired
reference is made when the slot takes the code, so discarding code cannot fail
for want of memory. Everything is released at context destruction whatever is
open.

**The record's compiled state.** An activation record may carry a frame base
and a return address (`grcore_activation_set_compiled`; `enter` keeps its
signature, and the fields are appended to `GRCORE_ActivationInfo`): the base of
the innermost compiled frame under that record and the address in its code that
it is stopped at. Compiled code stores them before a native call or a poll's
slow path. Zero in both clears it, which a record that pauses or whose frames
were rebuilt must do; the walk reads native memory and so is valid only while
those frames are on the stack. A record with no segment has nothing to bound
its frames, so the walk trusts its base and checks only alignment and order;
the caller keeps the state clear whenever its frames are not live. Only a JIT
record may carry the state, because only those count toward releasing retired
code. A compiled frame's `meta` and `site` are valid only while its code stays
registered, and entry slots live until the context is destroyed.

**The walk** (`a/compiled.h`) starts at the innermost record that carries
compiled state. A frame's code is found from its return address, its site from
the offset in that code; the caller's base and return address are the two words
at the frame's base. A return address in registered code continues the run; the
run ends only at the chain-end marker (part 5), and the walk goes on to the next
record outward that carries state (a compiled run under a nested activation). It checks that each caller base is eight-byte-aligned, above its
callee's and, when the record has a C segment, inside it; that the innermost
return address is in code at a site; and that runs ascend. **A broken chain is
never skipped.** `grcore_compiled_walk_next` returns `GRCORE_CWALK_BROKEN` with a
reason and stays broken, after yielding every good frame before the break. The
frame walk stops and says so (`grcore_frame_walk_broken`). Root enumeration has
no result channel, so it prints the reason and aborts: a skipped frame is a
missed root, which a collector turns into a live object freed, and stopping is
cheaper than that.

**Roots.** A's root source reports each VALUE slot of each compiled frame once,
as the address of the native slot, so a moving collector writes through it; only
what the site's stack map names is reported, so a raw word that looks like a
reference, an `I32` or an unmapped word never is, and nothing in a compiled
frame is scanned conservatively. Compiled frames are placed among the guest
frames, and paired with the guest frame each stands for (part 5); one with none
comes before the guest frames that were on the stack when its record was entered
(`base_frames`). A conservative range (a record's C
segment) is reported with every compiled frame's extent cut out of it (from the
base less the code's `frame_bytes` through the two saved words), so a segment
that is drawn too wide, or that spans its own record's frames, still scans only
the C words between them.

**The abstract frame.** The frame walk interleaves compiled frames with the
interpreter frames in the same order. A compiled frame carries its engine and
descriptor (from the registry), the identity and location of its site, its
native base and its site, and no guest frame: its `frame` reference is null and
the `stack.h` accessors refuse it. `grcore_frame_slot` and the new
`grcore_frame_slot_tagged` read its slots by the site's frame state, as they are
in the native frame with their representation, converting nothing (a counting
conversion in the tests stays at zero); a dead slot reads as raw zero. It has no
scopes to ask the engine about. Pairing a compiled frame with the guest frame a
compiled call pushes is part 5's.

Rejected: **a shadow stack of frame records**, pushed by every compiled call
(a store per call on the hot path of the very feature that exists to make calls
cheap, and a second source of truth that can drift from the real stack);
**scanning compiled frames conservatively** (AD-17 forbids it, a moving
collector could not update what it cannot prove is a reference, and an `I32` or
a spilled raw word would pin garbage); **a global registry shared by all
contexts** (a shared structure written on every compile and read at every poll
needs a lock or a hazard scheme, whereas under AD-22 each context finding code
by its own registry makes the owner thread the only writer); and **patching the
return address** to a stub that pops a side record (which breaks a return
predictor on every call and returns, and means a native unwinder, a profiler or a
debugger reading the stack sees addresses in no registered code). The walk costs
two registry bisections (the frame's code, and its caller's, to see whether the
run goes on), one search for the site and two loads per compiled frame, and
only at a GC point.

**Derived pointers and a collector that moves (AD-12, CAP-10).** The pass keeps
a site's derived pointers consistent with their base. For each derived pointer
it takes `delta = derived - base` from the two frame words as they are, parks
the delta in the derived pointer's own slot, lets the visitor update the base in
place, and then stores `base + delta` into the slot. The derived pointer is not
reported to the visitor: it points into the middle of an object, which a
collector's precise walk may not be handed. Nothing else reads the slot while
the walk runs, so parking the delta in it needs no memory and no limit on how
many derived pointers a site has. With a visitor that moves nothing, which is
every collector today, the slot is written with the value it already had. The
delta is taken from the words and not from the metadata's `delta`, so the pass
preserves what the code holds, and a site whose code holds a different offset
than it declared is not made worse by a move. A visitor with no `slot` function
leaves the slot alone. runtime-heap's relocation torture (a test-only mode that
moves every unpinned object at every collection) is what exercises this pass;
`CompiledRoots.ADerivedPointerFollowsItsBaseAndKeepsItsDelta` exercises it with a
visitor that moves every reference, and was seen to fail with the recomputation
removed.

The decision behind it is runtime-heap's relocation torture, a test-only build
mode that moves every unpinned object at every collection; its `design.md`
("Relocation torture") records the mode and the alternatives rejected for it.
This pass is the half of it that lives here.

A derived slot is the pass's own while the walk runs, because the delta is
parked in it, so `grcore_codemeta_validate` refuses a site whose derived slot is
also a live reference (the visitor would be shown the delta as one) or is named
by two derived entries (it would be subtracted twice). A chain, one entry's slot
being another's base, is refused by the checks of the base (it must be live) and
of the slot (it must not be), so it needs no check of its own. Two entries may
share a base.

Rejected: **reporting the derived pointer as a root of its own** (a precise walk
would find an address that is not the start of an object, and a moving collector
cannot update it without knowing its base); **recomputing from the metadata's
`delta`** (the declared offset can differ from the held one, and the held one is
what the code uses); and **a side array of deltas** (allocation in a pass that
runs inside a collection, which must not fail).

## A, part 5: calls between compiled frames (AD-28, CAP-1 to CAP-4)

Part 4 made a chain of compiled frames visible. This part is what a compiled
call needs from the core to be correct: a place the walk starts from that
compiled code can write, a run that ends definitively, a compiled frame and its
guest frame that are one frame, a rebuild of the whole chain, a native stack
measured in bytes, an entry slot that remembers a callee that cannot be
compiled, and a measurement of what the retired list holds. All of it is `free`,
appended to the headers, and `BITS`-only and interpreter-only behaviour is
unchanged. `runtime-jit`'s `design.md` ("Calls between compiled functions") is
the other half: the convention, the call sequence and the hooks.

**Why the part exists (CAP-6).** Calls as deoptimization exits were milestone 1's
defect (Corey, 2026-10-05): lang-tang's baseline JIT left compiled code at every
`CALL`, so call-heavy code ran slower with the JIT on than off, and the rule that
forced it ("no JIT frame calls a JIT frame") was story 15's, not an architectural rule. The
architecture already had what a compiled call needs (AD-17's precise walk of JIT frames,
AD-22's lazy deoptimization, the call GC-point kind in the code metadata); this
part is what was missing in the core. The protocol is `runtime-jit`'s ("Calls
between compiled functions"), the engine's side is lang-tang's ("The baseline
JIT"), the references updated in place are `runtime-heap`'s ("Calls") and the pause
over a compiled chain is `runtime-debug`'s ("Calls"); this section does not repeat
them. What this library rejected, each where it is decided below: a pointer to the
record, a thread-local or a global for the walk start; zero as the chain's end
marker, a registered entry stub, and counting frames; a per-function reservation;
counting native frames, a guard page and a per-function constant for the native
stack; and a bound or epoch for retired code (accepted and documented, 2026-10-09,
below). The call-heavy figures are lang-tang's, recorded once ("Calls, measured");
the micro-benchmarks of this library, below, are its own.

**Where the walk starts: a cell in the context.** Before any call that can reach
a GC point, compiled code stores its frame base and the return address of the
call in two words of the *context*, at an offset `a/layout.h` states
(`walk_cell_offset`). The record array grows by copy and so moves, and compiled
code cannot name a record, so the value cannot go in the record directly; the
context never moves and compiled code already holds it. Core moves the cell into
the innermost record at the next activation entry (so a native that records an
activation leaves the compiled run below it described by the record below) and
at every walk (`grcore_compiled_walk_begin`), and leaving a JIT record clears it,
so a later walk cannot read frames that were left. A cell that is set while the
innermost record is not a JIT one cannot have been set by compiled code, and is
a broken walk and never silently dropped: entering a record over it latches the
break, which every walk reports until the activations are gone. Rejected: **a pointer to the record**
(dangling after the array grows), **a thread-local** (code is shared between
contexts, a paused context resumes on another thread, and TSan sees a race that
is not one), and **a global** (one context's run is another's frames).

**A run ends only at a marker.** Story 2 ended a run at any return address in no
registered code, which is also what a corrupt word looks like, so a corrupt
return word silently dropped every outer frame's roots. The entry adapter of a
callable function sets its frame register to `GRCORE_COMPILED_CHAIN_END` before
it calls the first compiled function, so that function's saved caller base is
the marker, and the walk ends a run on it and on nothing else: a return address
in no registered code, met without it, is a broken chain, and enumeration aborts
with the reason. The marker is odd, so it is never a frame base (a base is
word-aligned) and is not a value a stack holds by accident. Rejected: **a
registered entry stub with a site kind of its own** (a metadata format change
for every reader, and a second registry lookup per run), **zero as the marker**
(what zeroed or overwritten memory looks like, which is the case this closes),
and **counting frames** (a count is as corruptible as the word it replaces).
`HandStack::build` leaves the marker, and `EveryBrokenChainIsAnErrorAndNeverASkipOrAnEnd`
grew the corrupt-return, missing-marker and look-alike-base cases.

**A compiled frame and its guest frame are one frame.** Every guest call pushes
the callee's guest frame, compiled or not, so each compiled frame has a guest
frame of its own, stale until a rebuild (compiled code keeps its values in its
native frame). Reporting both showed each activation twice and reported the
guest frame's stale VALUE slots as roots. A frame of a run of `n` frames entered
with `base_frames` guest frames stands for the guest frame at index
`base_frames - 1 + (n - 1 - depth)` from the outermost: the run's outermost frame
is the function the interpreter entered. The compiled walk counts a run on a copy
of itself, by the same step it walks with, so the count and the walk cannot
disagree, and each frame reports `run_depth` and `run_length`. The pairing is a
claim about the stack, so it is checked (the guest frame must be the same engine
and function as the site's identity) and where it does not hold both are
reported as before, which can retain too much and never too little. A paired
frame is shown once, by its identity and its stack map, with the guest frame in a
new `guest_frame` member (`frame` stays null: the `stack.h` accessors would read
the stale slots), and the root pass skips the guest frame's slots but still runs
its engine's `roots` hook, since what that reports is not a slot. A guest frame
above the innermost compiled frame (a callee pushed and not yet entered) is an
ordinary frame.

**One rebuild for a whole chain.** `grcore_compiled_rebuild` rebuilds every
compiled frame of the innermost run (down to the innermost activation record)
into its existing guest frame, so nothing is inserted and no offset moves. It
checks everything before it writes anything: that the run walks and ends
cleanly, that each frame's guest frame is there, of the same engine and function
and with as many slots as the frame state, that the reservation holds every
converting location of the chain, and that the engine can convert them; a
refusal changes nothing. It then converts in AD-27's two phases across the whole
chain (null in every converting slot of every frame, convert every raw value into
a cell, write the slots), so no frame is seen half raw, and a `DEAD` location
leaves the guest frame's own word (a frame that keeps a header word the compiled
code does not know is better left with it) unless the engine's slot kind for that
slot is VALUE, in which case the word is nulled: no collection updated it while
its frame was paired, so it may name an object that moved or was freed.
Each rebuilt frame also takes its compiled frame's poll position: a caller's call site,
the innermost frame's exit site. Its pairing id stays what the engine set, since the
frame was paired by it. Until then a guest frame has the identity it was
pushed with, its function's entry, and the interpreter that resumes a rebuilt frame
can read it before it polls (a caller waiting under its callee, a frame resumed at a
named exit, which is not a poll). This used to be each engine's deopt hook's job;
lang-tang did it and lang-wasm, the second engine, did not, so its callers reported
their function's entry after a deopt. Leaving it to the hook was rejected for that
reason: the rule is the same for every engine and the rebuild already has the frames
paired. An identity of another engine is a refusal like the other mismatches.
`keep_frames` is how an unwind rebuilds only what survives: a frame whose guest
frame is at or above that index is not converted, because it is about to be
popped. On success the record's state is cleared and the record is marked
*rebuilt*. The reservation, which the one-frame rebuild took at a fixed size, is
extended by each compiled call (`grcore_deopt_reservation_extend`) by the callee's
maximum and given back when the call returns (`retract`, which cannot fail); the
memory is taken at the call, where a refusal can still be answered by exiting at
the call site, and the rebuild that a guard fifty frames down starts cannot fail
for want of a cell. A chain's rebuild needs the *sum* of its frames' converting
locations at once, which is why a per-frame reservation (what story 1 had) is not
enough.

*A defect in story 2, found here.* `grcore_activation_leave` required the guest
stack to be as it was when the record was entered, which catches an engine that
forgot to pop. After a chain rebuild that can never hold: each compiled call
pushed a guest frame above the record's base, the rebuild fills them in, and the
interpreter finishes them after the native frames return, so an engine could not
leave the record at all and so never release retired code. A *rebuilt* JIT record
may now be left with its guest frames in place, and never with fewer than it began
with; a record whose rebuild was refused keeps the strict rule.

**The native stack, in bytes.** Native depth was a count of activations, which
says nothing about the stack compiled code and its helpers have used. A budget in
bytes is an option (`grcore_options_set_native_stack_bytes`); `run` and `resume`
set a limit word in the context from their own stack pointer less the budget (a
resume may be on another thread, so another stack), a re-entry that finds none
sets it, and `run` clears it when it ends because it names a stack nobody is
running on. The re-entry that set it clears it when it is left, for the same reason:
the word otherwise outlives the frame it was measured in, and a later compiled call
made from an engine that never entered through `run` would be measured against it. Each callable function compares `rsp`, less its own frame, with the
word in its prologue (the offset is in `a/layout.h`), and below it deoptimizes the
chain at the call site; only the guest-depth budget gives a verdict, so verdicts
agree across tiers. The budget is a total for compiled code and the C code under
it (the push hook, a collector), so it must leave room for them. Rejected:
**counting frames** (a function's frame is not a constant, and a native that
recurses counts for nothing), **a guard page and a fault handler** (a fault is not
a place to rebuild fifty frames from, and a signal handler on a thread the
embedder owns is not ours to install), and **a per-function constant** (the
function that overflows is the one that did not know how much stack its callees
would use).

**An entry slot can be marked refused.** A call finds three kinds of slot word
with one compare against one: above it, compiled code to call; zero, empty, so
the engine is asked to compile; `GRCORE_ENTRY_REFUSED`, which an engine puts in a
slot whose function cannot be compiled (`grcore_entry_slot_refuse`, which retires
any code the slot held and cannot fail), so that a callee that cannot be compiled
is an exit that costs one compare and no hook. A later set (a tier-up) or clear
replaces the mark; setting an entry that is not above it is refused, so no code
address can be mistaken for it.

**What the retired list holds, measured.** Retired code is released only when no
JIT activation is open (AD-28), so one compiled run that stays open while its
slots are replaced retains every replaced function. `grcore_code_retired_peak`
records the high-water mark of the list (retired ranges and retired slot code
together). `Calls.RepeatedReplacementUnderOneLongLivedActivation...` in
runtime-jit replaces one function 200 times under one open JIT record: the peak is
400 references (a retired slot reference and a retired range for each, which
name the same code), 832,640 bytes are held (4,163 per replaced function: its
page, and bookkeeping), and everything is released when the record is left. The
growth is linear in the replacements made during the longest-lived activation, a
function costs one page, and replacements happen once per tier-up or deopt of a
function (a function that is discarded after eight deopts, as lang-tang's is, is
replaced at most eight times), so no bound or epoch is added; the figure, and the
statistic that makes it re-measurable, are the evidence, and a long-lived embedder
that disagrees has the number to argue with.

*Decided (Corey, 2026-10-09): accepted and documented, an open risk owned by this
library's epoch.* lang-tang measured the same list with discards made under an open
record (a compiled function calling a native that re-enters guest code,
spec-runtime-calls story 9): the retired peak is exactly twice the functions
discarded (2, 10, 80, 400, 2,000 for 1, 5, 40, 200 and 1,000), linear, and all of it
released when the outermost record is left; lang-tang's "Calls, measured" has the
run. A function is discarded once, so the list is bounded by twice the functions of
the program, and what it costs is code held in proportion to the program for as long
as one record stays open. The peak sits exactly on that bound rather than inside it,
and no test would catch a regression that kept the list at exactly twice the discards
(or at any figure under the bound). What would reopen it: a long-lived record that outlives
many discards (a host that keeps one nested activation open across a long run of a
large, thrashing program). The remedy then is an epoch (free what no open record can
reach, not only when none is open), which is this library's design and is not
started.

**Tail calls ask nothing new of the core (AD-28, CAP-8).** A compiled tail call
replaces the caller's native frame and its guest frame (`runtime-jit`'s `design.md`,
"Tail calls"), and the core's API already covers the guest half: the engine's `tail`
hook extends the reservation by the callee's maximum, makes room
(`grcore_stack_reserve`, for a callee whose frame is larger), gives back the
caller's extension (`grcore_deopt_reservation_retract`), pops the caller's guest
frame and pushes the callee's. Everything that can fail is before the pop, so the pop
and push cannot, which is why there is no "replace frame" call: it would be reserve,
pop and push, and one more thing for every engine to call. What the walk needs holds
without a change, by reasoning that the tests check from outside:

- *After the jump the callee's frame holds the replaced caller's saved base and
  return address* in the two words at its base, so `grcore_compiled_walk_next` reads
  the callee as a callee of the original caller. A run still ends at the marker or at
  the caller, a chain after a widening or narrowing tail call is walked once per frame
  with its own identity (`Tail.ACollectionInAFiftyDeepChain...` in runtime-jit: fifty
  frames, the outermost saved base the marker), and the pairing is still positional
  because the hook replaced the guest frame as the jump replaced the native one:
  compiled frames and guest frames correspond one for one.
- *The walk-start cell holds a dead frame after the jump* and is not cleared. It is
  read only after a store that precedes every call that can reach a GC point, the
  native-stack stub stores it itself, and the entry adapter clears it when it leaves,
  so no walk reads it stale. Clearing it at the jump would be two stores per tail call
  for a value nothing reads first.
- *The guest depth does not change*, so the depth budget gives the verdict the
  interpreter's own tail call gives (a million-deep tail recursion fits a limit of
  one hundred, and a non-tail one hits it at the same depth in both tiers); *a rebuild*
  of a chain a tail call went through rebuilds the callers' and the callee's frames,
  nothing else, from a reservation that holds the callee's cells and not the replaced
  caller's (`Tail.EveryTailCallReplacesTheReservationExtension...`).
- *An unwind or a record's `leave`* sees the guest frame count it began with or more:
  a tail call never lowers it, so the rule that a rebuilt JIT record may be left with
  guest frames above its base and never with fewer is untouched.

**Natives called from compiled code ask nothing new of the core either (AD-28, AD-17,
CAP-7).** `runtime-jit` calls an engine's native directly and stores the walk-start cell
first (`runtime-jit`'s `design.md`, "Calls to natives"); what the core has to give, it
already does, and the story that added the call found no need to change it:

- *The cell, and the record a native opens.* A native that opens an activation record
  (`GRCORE_ACTIVATION_NATIVE` for a leaf-ish one that only wants its own frame pinned,
  `GRCORE_ACTIVATION_REENTRY` for one that runs guest code) moves the cell into the record
  below at `grcore_activation_enter`, so a compiled run under the native stays described
  by the JIT record it belongs to, and a nested run of its own sets the cell afresh. A
  native that opens none is walked from the cell directly, which is what a collection in a
  leaf native needs. The library opens no record on a native's behalf: that would be a
  core call on every native call, and most natives need neither.
- *The segment is the native's frame, and no helper makes it.* The fixture's `NativeScope`
  gives `[stack pointer of the native - 256, base of the innermost compiled frame)`: the
  low end is read from `rsp` in the native itself, the high end from the walk-start cell,
  so the range takes in the native's own frame *and the stack arguments the call made*
  (which the compiled frame's extent does not cover and a native's frame does not either),
  and `visit_range` cuts the compiled frames out of it. A helper that made this would be
  two intrinsics and a read of a layout word, and would hide the rule that matters, which
  is that a native pins what its frame holds and must not rely on an argument being
  updated; so none was added. The contract is in `runtime-jit`'s `natives.h`.
- *Depth.* A `JIT`, `NATIVE` or `REENTRY` record enters the native-depth budget. An interpreted
  nesting costs one unit a level (the REENTRY record); a compiled nesting costs two (REENTRY and JIT), and a
  compiled outer run costs one more than an interpreted one. So the same budget refuses a program that nests
  compiled natives at about half the depth the interpreted run reaches (budget 4: three runs interpreted, two
  compiled), and the same *interpreted* nesting needs a budget one larger under a compiled outer run
  (`Natives.ARefusedRecordMakes...` and `...ARefusedJitRecord...` measure both). That is AD-21's accounting and
  not a difference between tiers' verdicts in kind: the native sees a refused `grcore_activation_enter` and
  returns the status that unwinds, in both, and an engine whose wrapper wants equal depths must not count the
  JIT record (story 9's to decide).
- *A record that was rebuilt cannot be left with fewer guest frames than it began with.*
  An unwind that finds no scope in a compiled run pops the frames above the run's entry
  frame in the `deopt` hook, but the entry frame itself, which the record counted when it
  began, must stay until `grcore_activation_leave` has run, and the caller of the run
  pops it afterwards. The rule is `grcore_activation_leave`'s, unchanged; an engine that
  pops the entry frame in the hook is refused at the leave, so the fixture's hook leaves it
  and `run_compiled` pops it after the record is left.
- *The limit word.* A nested compiled run must not call `grcore_context_native_limit_here`
  again: the limit is the outer run's, set from the stack pointer the outer run began at,
  and the nested run's deeper frames are measured against it. (The nested re-entry's own
  `grcore_activation_enter` sets it only if it finds it unset, as before.)

## B, part 3: context snapshots

A snapshot (`b/snapshot.h`) is the first thing in this library that outlives
the context it describes. It is the seam kept for CAP-11: a context
started from a frozen, pre-initialised image gives the output of one
initialised from scratch (AD-12, AD-19, AD-20).

**What a snapshot is.** A list of named byte blobs, one per registered key that
has snapshot hooks, written by the keys; the core does not know what is in
them. It stores no host pointer and no address (a reference a key writes is an
index, a host function is a name), is immutable once made, counts references
with an atomic (retain relaxed, the release that reaches zero acquire-release,
as `GRCORE_Code` does), keeps its own copy of the allocator it was made with
(it is not the context's, since a snapshot may outlive the context), and may be
restored any number of times, into contexts on any thread, concurrently.

**A snapshot is its bytes (RC-17, RC-46).** A take writes one canonical byte
form, and every restore reads its blobs out of it, so the form a host stores
is the form every restore in the test suite has been through. There is one
form, not an in-memory form beside an encoding. `grcore_snapshot_bytes` lends
the bytes out, and `grcore_snapshot_from_bytes` copies bytes from anywhere
and checks the whole container before a snapshot exists. The layout is
little-endian, with fixed-width fields, no padding and no host-sized field,
so bytes written on one host load on another of either byte order or word
size:

    prefix  "GRCSNAP\1" | kind u16 (1) | version u16 (1) |
            producer length u8 | producer | build identity length u8 | build identity
    core    flags u8 (bit 0: paused) | pause line u32 | fuel used u64 |
            fuel limit u64 | memory limit u64 | guest depth limit u64 | native depth limit u64
    blobs   count u32; each: name length u16 | name | identity length u8 | identity |
            data length u64 | data

Nothing may follow the last blob. The prefix is the container floor every
byte container in the stack begins with. A reader answers
`GRCORE_ERR_CORRUPT` only for bytes that break the format they claim (a
truncation, a length past the end, trailing bytes, a reserved flag bit, a
nameless blob, a NUL in a name, two blobs of one name). It answers
`GRCORE_ERR_UNSUPPORTED`, with a reason, for a well-formed container it
cannot use (another kind, a later version, another producer, another build
of this library), so a host can tell "rebuild the image" from "restore from
backup". More blobs than `GRCORE_SNAPSHOT_MAX_BLOBS` is `GRCORE_ERR_LIMIT`.
The build identity is a digest of this library's sources and flags, so until
a decision says which containers a later build must read, a container is
private to one build.

**Every key says whether it is snapshot state, and who writes it (RC-46).**
`GRCORE_Key` has a last member, `snapshot_identity`, normally the owning
library's build identity. It is a property of the key and not of one take:
a key's definition is compiled into one build of one library, so every blob
it writes has the same writer. (What does vary at run time, such as an
engine's feature set, belongs in that engine's own section.) A take writes
the identity into the key's blob, and a restore compares each blob's
identity with its destination key's before any hook runs. Another build's
blob is refused as unsupported, naming the key, before a byte of it is
trusted, and no hook can forget the check. A blob's contents are its key's,
written with little-endian helpers (`writer_u64`, `writer_u32`), and read as
hostile input: every count, length and index is checked before it is used.
*Rejected:* the hook declaring the identity through the writer, and checking
it through the reader. That asks every hook to remember a check that the
core can make once, and it puts a static fact about the key into a per-call
API.

**The failure record.** A take or restore that fails leaves its result, the
name of the key it came from (none for a refusal of the core's own) and a
static reason in the context's failure record
(`grcore_context_snapshot_failure`), so a refusal names what refused: a
second engine's key, or the heap. A hook adds its own reason
(`grcore_snapshot_writer_refuse`, `grcore_snapshot_reader_fail`). A call that
succeeds clears it.

**An engine's key cannot be left behind.** The same member says whether a
key's state belongs in a snapshot. NULL means it does not: a host's or a
tool's key, which the host registers again on the destination, as for a
fresh run, and which must then have no hooks. Non-NULL means it does. With
hooks, the key's blob carries it. Without hooks, the key's state cannot be
in a snapshot, so a take of its context, and a restore into one, is refused
and the failure record names the key: an engine's state is never silently
dropped. A hooked key must have an identity. `GRCORE_KEY_INIT` takes the
member positionally like every other, so each key's definition answers the
question. *Rejected:* a default of "not snapshot state" for keys that leave
the member out. That default is exactly how an engine's key would be left
behind. *Rejected:* a call on the context that marks a key, since whether a
key is snapshot state is a fact about the key and not about one context.

**When one may be taken (AD-20).** By the owning thread only, with the context
paused or parked outside `run`, with no fuel scope open and no nested
activation; the guest stack's own hook adds "no activation record and no budget
scope record". Every refusal is `ERR_INVALID` and
changes nothing: the keys' shape is checked before anything is allocated (a key
with `snapshot` but no `restore` or `settle`, no name, no identity, more than
one registration or a name another hooked key has; a key with an identity and
no hooks), and a hook that refuses frees the
partial snapshot. Reading a running or at-poll context is never allowed, which
is AD-20's rule for reading guest state and not a restriction added here.

**Restore is create-then-fill, and atomic.** The host builds the destination as
it would for a fresh run, registers the same keys, and calls
`grcore_context_restore`. The structure of the call, and not the care of each
hook, is what makes it atomic:

1. The key set must be the snapshot's exactly: every blob has a destination key
   of its name, and the destination has no hooked key without a blob. (A key
   without hooks and without an identity is not part of any snapshot, and the
   host registers it again.) Every blob's writer is its key's identity, or the
   restore is unsupported, naming the key.
2. **CHECK**: every key, in snapshot order, is asked whether the blob fits,
   and must change nothing. A mismatch (an engine table, a program, a heap
   codec, a root layout) is refused here, before any change.
3. **APPLY**: every key builds its state, in snapshot order. A failure (the
   destination's budget, an allocation) undoes the keys applied before it,
   newest first, through their ABANDON settle.
4. **PREPARE**, in the destination's registration order: each key proves that
   COMMIT cannot fail and allocates whatever it needs; a failure abandons
   everything.
5. **COMMIT**, same order, cannot fail; then a paused snapshot makes the
   destination paused.

`settle` is a separate hook, run after every APPLY, because state that refers
across keys (the heap writes root slots, which live in the frames and the
engine's own tables) can only be finished once every key has built its part;
no outcome depends on the registration order (PREPARE and COMMIT follow it only
to be deterministic, after every APPLY), so two keys need not know which was
registered first. The three modes of `settle` exist because a
commit that can fail after another key has committed has nothing to roll back
to: PREPARE is where it may fail, and COMMIT is final.

**What the core itself captures.** Whether the context was paused and the line
it paused at, the fuel it had used, and its fuel, memory and depth limits. It
never captures memory in use, which the destination's meter counts as the
keys rebuild their state. A restore sets fuel used from the snapshot, so a
deterministic run counts on as if it had not stopped, and a snapshot taken
again after a restore is the same bytes. The limits are written as a record
of the source and are not applied. Restoring a paused snapshot leaves the destination paused, so
`grcore_resume` continues it, with the entry function and its state the host
supplies in the restore environment (a function address cannot be in a
snapshot); the pause location's file is borrowed from the host the same way.
Not captured, supplied again as for a fresh run: the group, the options and
budgets (the limits are the destination's), the page
provider and allocator, the request port, the keys that have no hooks, and the
keys that paused it (a restored context reports none, and the unwind result its destination's last life left is cleared).

**The guest stack's snapshot hooks (A).** The stack's own key (`runtime-core.guest`)
has hooks, so every engine's frames travel with a snapshot without the engine
writing them. The blob is the engine table by name and the frames, each header
written field by field and each slot as one little-endian word, never the
struct's own bytes, whose order is the host's.
Frames are position independent (links are offsets and a header's tag is a
function of its own offset), so they land at the same offsets in the
destination and every link stays true, and the poll identity in each header
travels with them. The one thing in a frame that is not data is a `VALUE` slot,
which holds a reference into somebody's heap: it is written as **zero** (the
engine's `slot_kind` says which), and the owner of the reference writes it back
at settle, which is why the heap's root enumeration must give the same count at
take and at settle. A `RAW` slot is written as it is.

Take is refused (`ERR_INVALID`) with an activation record or a budget scope
record open: those are the host and native frames and the template boundaries
that AD-20 says have no place in a frozen context. Restore refuses, in CHECK
and before anything changes, a destination whose engine table is not the
snapshot's (same names, same order: a header names its engine by position), a
destination that already has a frame, an activation or a scope, and a blob that
is not a well-formed stack (a frame whose tag, link or size is wrong; the
counts are checked against the frames themselves, so a blob that lies about its
size cannot make the copy overrun). The destination's *own* depth and memory
budgets are what limit it: each restored frame enters the depth count, and a
snapshot deeper than the destination allows is `ERR_LIMIT` with the depth
counted back and the stack as it was; the buffer is grown through the context's
counting allocator, so a budget or an allocation failure ends the same way.

*Rejected:* a relocating restore that rebuilt the stack frame by frame through
`grcore_stack_push`. It would renumber nothing here, but it would run the
depth and growth logic once per frame, and a mismatch in the middle would leave
a half-pushed stack for the key to unpick; copying a validated buffer and
setting three counters has one place to fail.

**Rejected alternatives.**

- *Copying the context's memory.* The page provider picks addresses, so a byte
  copy needs the same addresses, ties a snapshot to one process layout and
  cannot be shared; and it carries every function pointer into a "frozen"
  object, which the seam forbids (AD-12).
- *A registry of serialisers in the core.* The core would then know what a heap
  and an engine are (AD-1). Keys already name who owns what; the hooks are one
  more field of the thing that already identifies them.
- *Hooks that restore in one pass.* The heap restores before the engine has
  rebuilt its frames if it was registered first, and the order a host registers
  in must not decide what a restore means; two passes (apply, settle) remove the
  dependence. A rollback needs a PREPARE that cannot be skipped, so settle has
  three modes rather than a second hook.
- *A snapshot that refuses nothing.* A blob with no key, or a key with no
  blob, is a context that would be partly restored; it is refused as the
  mismatch it is.

## B, part 4: the sampling profiler

`b/profile.h` answers CAP-12: where a guest's time goes. It is one keyed
registration, phase OBSERVE (AD-5, AD-19), with one request kind that belongs to
that key, and it is the one service the core adds to the poll.

**A sample.** Anything that posts the kind makes the *next poll* take one sample.
The OBSERVE handler sees its own kind pending, clears it (the debugger and the
JIT clear theirs the same way), and walks the frames innermost first through
`grcore_frame_walk_begin` and `_next`, which is legal because `poll_slow` leaves
the context at-poll for the whole poll. The innermost frame's location gets a
*self* hit; every distinct location in the walk gets an *inclusive* hit, so a
recursive function counts once per sample. A poll with an empty guest stack is a
sample counted in `no_frame` (a subset of `samples`) that adds no entry.

The profiler knows no engine. It reads a frame only through the engine
descriptor's `locate`, so one profiler serves Tang, a later Wasm engine and the
JIT, and because a poll identity is the same on every tier (AD-18) the profile
of an interpreted run and the profile of a JIT run of one program agree. It
includes nothing from `runtime-heap`, `runtime-jit`, an engine or the debugger.

**What the handler may do.** It votes nothing, charges no fuel, changes nothing
the guest can see and allocates nothing. The location table is a fixed capacity
(512 by default) set at attach and taken then through the context's counting
allocator as one block each for the entries and the hash index; a location that
does not fit is counted in `dropped` and never allocated for. Locations are keyed
by the *text* of the file and the line, not by pointer, because an engine may
hand out two pointers to equal strings; the profiler keeps the first pointer it
saw, which `GRCORE_Location` already says must outlive the context's use of it.
It commutes with every other OBSERVE and DECIDE handler, which the phase-shuffle
test checks over many seeds.

**Triggers.** `grcore_profiler_request` posts the kind through the context's port
from any thread. `grcore_profiler_timer_start(interval_us)` runs a thread that
calls it every interval. The timer holds only a retained port and the kind and
touches no guest state (AD-4, AD-6); the key's `destroy` stops it and joins it
before the profiler is freed, so a context destroyed while the timer runs is safe
(the TSan target exercises this). A zero interval, one under `GRCORE_PROFILER_MIN_INTERVAL_US` (100 us, refused rather than clamped: a period of a microsecond spins a core) and a second start are refused.
The sample rate is the host's: a tick that finds a sample already pending merges
with it, so a guest that polls rarely is sampled at its poll rate.

This is the one place the core starts a thread of its own. It is an opt-in
convenience over `grcore_port_post`, which any host thread could call, and it is
the only part of the library that sleeps.

**Safepoint bias, stated.** A sample is taken at the next poll after the request,
so time between polls is charged to the poll that ends it: in a loop, to the
loop's back-edge poll. The bias is the same on every tier. It is the price of
reading a guest stack only where it is consistent (AD-4: another thread acts on a
context only by a request), and it means a profile says "where the guest was when
it next could be asked", not "where the CPU was".

**Reading.** `grcore_profiler_report` copies entries (file, line, self,
inclusive) into a caller array, ordered by self descending, then inclusive
descending, then file text and line, so a report is deterministic; it fills a
smaller array with the first entries of that order by insertion, with no scratch
memory. It and `grcore_profiler_reset` (which empties the table, so its locations
are free again) are the owner's and are refused inside a poll. Neither allocates.

**Snapshots.** The key has no `snapshot` hook, so the profiler is part of no
snapshot: a context with one snapshots and restores, and the restored context has
none, as the host attaches again on the destination.

**The fast path.** Nothing here is on the poll's fast path: a context with no
profiler, or no sample pending, runs exactly the code it ran before. The poll
benchmark agrees (`poll-fast` 1.51 ns and `stack-poll` 2.65 ns with the profiler
compiled in, 1.58 and 2.68 without: best of 7 repeats each, one build of each; the
difference is within the noise of the machine, a few percent, and the profiler
puts nothing on the path). A sample itself costs
about 100 ns at depth one and about 30 ns per further frame (`profile-sample-1`,
`profile-sample-32`), post included, so a 1 kHz timer costs on the order of a
ten-thousandth of the guest's time.

*Rejected:*

- *SIGPROF with a program-counter sample.* A signal handler cannot walk a guest
  stack that may be mid-push, and AD-4 allows another thread to act on a context
  only by a request.
- *A sampler thread that reads the guest stack.* The stack belongs to the owner
  (AD-6); a thread reading it races every push.
- *Counting at every poll.* That is instrumentation, not sampling, and it adds to
  the fast path every guest pays.
- *Allocating a new entry in the handler.* A handler is read-only and is given no
  allocating API; a fixed table, with a counted overflow, keeps that true and
  makes a full table a measurement rather than a failure.

## B, part 5: the cross-heap handle table (CAP-14)

A context that must keep a reference to a value in *another* context's heap
(an untrusted WebAssembly module in its own context, holding a value of the
language that made it) cannot hold a pointer: the other heap moves and dies on
its own thread. `b/handles.h` is the one way. The group owns a table of
entries. Each records an opaque 64-bit *value word*, the context that **owns**
it (whose heap the word names a value in) and the context that **holds** it
(was given the token). The holder keeps a `GRCORE_HandleToken`, a name and
nothing more: only the owner, on its own thread, can turn it into the word
(`grcore_handles_resolve`), which is what lets an owner's poll execute a
holder's request without ever handing out a pointer into its heap.

**Roots reuse the root-source mechanism.** The first entry a context owns
registers one root source with it, whose enumeration reports each owned word as
a precise slot. A moving collector rewrites the slot, so the next `resolve`
returns the moved word, and a released entry is simply no longer enumerated.
The table therefore has no trace callback and no layout knowledge: the word
*is* the root, and what it means stays the owner's. The enumeration holds the
table's lock, so a visitor must not call the table; a collector's visitor
rewrites a word and returns.

**Tokens never come back.** A token is a 64-bit generation, a 32-bit index and
a 32-bit table tag. The generation is one counter for the whole table, taken at
issue and never reused; a table that has issued the last one refuses another
(`GRCORE_ERR_LIMIT`) rather than wrap. The index is reused, which is why the
generation is table-wide: a per-entry generation restarts when its entry is
reused, and the stale token of an earlier use would then be valid again.
`inspect` is the holder's per-call check (live, tombstone or stale); a context
that is neither holder nor owner is told only `FOREIGN`.

**A dead owner leaves a tombstone, a dead holder releases.** The table is told
by `grcore_context_destroy`: what the context owned keeps its entry with the
word dropped, so a holder learns that the target *died* rather than that its
token is bad; what it held is released. A tombstone is freed by its holder and
counts against the holder's limit until then. A holder is named to the owner
that pins for it by a checked name (`GRCORE_HandleHolder`: a never-reused serial
and a slot), obtained on the holder's own thread, so an owner on another thread
never holds a pointer to a context that may die; a dead holder is refused.

**Threads and budgets.** One mutex guards the table. Every call that names a
context needs the calling thread to own it, so the context's own fields are
touched only by that thread; no other lock is held under the mutex. Live
entries are limited per holder and in total, set by `grcore_handles_set_limits`
(zero is refused: it could be read as unlimited or as the default); memory is
charged to the group's meter and is given back when the last participating
context is destroyed. A snapshot does not capture entries, so a restore into a
context that owns some is refused.

**Rejected:** a per-entry trace hook supplied by the owner (a second root
mechanism for the same job, and a way for a module to write what it likes); a
per-entry generation; freeing an entry when its owner dies (the holder could
not tell a dead target from a bad token); a context pointer to name the holder
(a use after free by construction); a mutex per context's list (the sections
are short, and contention is a measurement to be made, not a guess). Not built
here: token *operations* (a holder's request is an ordinary request to the
owner, AD-4), and the cycle tracer across heaps, which will want the per-owner
root enumeration already there.

The tests are `tests/unit/test_handles.cpp`. They are proved by
`tests/planted/` and `tools/check-planted.sh`: twenty defects planted one at a
time into a throwaway copy of the tree (a reused generation, a missed root, a
release that leaves the object alive, a lost lock among them), each of which
the named test must fail, with the control passing once it is taken out.

## B, part 6: the host-type header (AD-29)

A host (an embedder, a native or a Wasm module) can define a type of value
that guest code holds: an instance carries a pointer to its type's
descriptor, a fixed number of value slots and a fixed number of raw bytes.
What such a type *is* has to be the same under every engine that runs it, or
a module would describe its type once per engine and a snapshot taken under
one engine could not be checked under another. What its instances *do*
(operators, attributes, calls) is each engine's. So the descriptor is split:
`b/hosttype.h` holds the engine-neutral header (`GRCORE_HostType`: name,
version, slot and raw-byte counts, flags for `thread_safe` and value copy
semantics, `user`, a finalizer, and the pair of hooks that write the raw
bytes into a snapshot), and each engine appends only its operation table.
A slot is strong unless the header lists it in `weak_slots`. The header is in
B because a host writes it: it is part of the embedding surface, not of the
frame protocol.

**Weak slots are declared, in the instance.** A host type that caches guest
values without keeping them alive needs weak slots, and the first answer, a
weak object of the engine's own per weak slot, costs an allocation and an
indirection per slot and a collector entry per object. So the header lists the
weak indices (`weak_slots`, strictly increasing, below `slot_count`, so the
check is one pass with no allocation and a repeat is refused rather than
folded), and the slots stay in the instance. Three things follow from keeping
the declaration engine-neutral:

- *Placement is core's.* `grcore_host_type_slot_place` puts the strong slots
  first and the weak ones after them, each in index order. The weak slots are
  then one run, which is the form a collector's per-object weak range takes
  (the heap's `GRHEAP_WEAK_RANGE` reads first offset and count from the
  object), and two engines agree on where every slot is.
- *The encoding is the engine's.* A weak slot holds the same value word a
  strong one does and is judged through the engine's value codec, so the
  header names no codec.
- *No host code runs at a clearing.* The header has no cleared callback. The
  host sees an emptied slot by reading it; an engine that must react does it
  in a hook of its own that runs no host or guest code, which is the
  collector's rule for anything that runs during a collection.

Which slots are weak is declared metadata, so the table hash covers the list.
It is appended only when the list is not empty, so every type without weak
slots keeps the hash it had before they could be declared, and a snapshot
taken then still checks.

**The table is found by `size`, not by a member offset.** An engine's
descriptor is the header followed by its table, which begins with its own
`size_t` size, and the engine reads it at `grcore_host_type_table`, `size`
bytes past the header. A host compiled against an older, smaller header puts
its table right after that header, so an engine that read the table at the
offset it was compiled with would read the host's table as header members.

**Size rules.** Below `GRCORE_HOST_TYPE_MIN_SIZE` (through `user`) or off
the header's alignment is refused; a smaller size reads the members it lacks
as empty (`grcore_host_type_check` returns that view). A *larger* size is
accepted only when every byte past what this version knows is zero. This is
stricter than the root source and the engine descriptor, which ignore a
member they do not know: a member there adds a capability the caller may go
without, while a member here declares something about the type (a later slot
flag, say), and running a type with a declaration ignored is running another
type.

**The table hash** is what two descriptors with one name and version must
agree on. It covers exactly the declared metadata AD-29 lists (name,
version, slot and byte counts, the set of operation identifiers the engine
says the type implements, `thread_safe`, copy semantics) and no address, so
it can be compared across processes and targets: FNV-1a over a fixed
little-endian encoding of those fields (the name's length before its bytes,
under a domain string), the operation set folded in as a sum of mixed terms
so its order does not count, and a splitmix64 finish. An identifier listed
twice is refused rather than folded, so a table that lists one twice is not
silently another set. The tests pin three values, computed independently of
the C code from the encoding, and the cross builds run them.

**Rejected: the whole descriptor in core, with a generic operation table.**
The operations take each engine's values and call objects, which core does
not know (AD-1); a generic table would be a table of `void *`.

**Rejected: a finalizer and snapshot hooks in each engine's table.** The
collector, which is engine-neutral, runs the finalizer, and a type's raw
bytes must round-trip through a snapshot the same way whichever engine took
it, so these belong to what the type is.

**Not here.** The registry, its seal and the identity tuple (registry id,
generation, name, version) are a separate piece; so are the collector's side
of an instance (slots traced, raw bytes canaried and scanned under torture,
the finalizer given a copy) and an engine's own checks (a value type with raw
bytes and no copy operation is refused at registration, because the copy
operation is in the engine's table).

## B, part 7: shared byte regions (RC-10)

A shared byte region is a block of memory that several contexts of one group
read and write at once: the data block a SharedArrayBuffer implements. It
belongs to the group, not to any context's heap, so no collector moves or
frees it. `b/region.h` is the interface.

**It never moves.** A region reserves its maximum length, rounded up to
pages, when it is created, and grows by making more of that reservation
usable. Its base address is fixed for its life, so a pointer an engine
compiled or cached stays valid while another thread grows the region.

**The length is published after the bytes are usable.** `grcore_region_grow`
runs on any thread, serialized per region. It refuses a length past the
maximum (`ERR_LIMIT`) and a shrink (`ERR_INVALID`, as growable buffers
refuse one). It then commits the new pages and charges them to the group, and
only then stores the length. `grcore_region_length` reads it with acquire
ordering. A reader that sees a length can therefore touch every byte below it,
and a grow that is refused (by the group's limit, or by the pages) leaves the
length where it was. New bytes read as zero.

**Growth is in the total order of `Atomics`.** The store is sequentially
consistent, and `grcore_region_length_seq_cst` reads with a sequentially
consistent load. ECMA-262 reads a growable shared buffer's length `seq-cst` in
most places, so a program may combine a growth with an `Atomics` operation on
another buffer: thread A grows, then loads x; thread B stores x, then reads the
length. A release store and an acquire load allow both threads to read the old
value. The bounds check of a plain access does not need the order and keeps the
acquire load, which is cheaper on some processors.

`test_region.cpp` runs that store-buffering shape for many rounds. What it can
show depends on the processor. On x86-64 every load is ordered after an earlier
locked instruction, and the store is one, so no weaker order in this source
fails there. On AArch64 a release store and an acquire load compile to the same
instructions as the sequentially consistent ones (`stlr`, `ldar`) unless the
compiler may use `ldapr`; a relaxed read of the length is the defect the test
can see. The test first tries the shape with nothing ordered, and skips by name
where the machine never shows the reordering, because there it proves nothing.

**Charged to the group, once.** The committed bytes, in whole pages, go on
the group's meter, where the group's limit applies to them, and
`grcore_group_region_bytes` reports them. They come off when the last
reference goes, and never earlier.

**References and membership.** The host holds references
(`grcore_region_retain` and `_release`, any thread). A context that uses a
region attaches it on its owner thread. Attaching takes one reference however
many times it is repeated, detaching gives it back, and destroying the
context detaches everything it still holds. A region of another group is
refused. A group cannot be destroyed while a region lives. A context with a
region attached cannot be snapshotted or restored, because shared memory is
no one context's state to save or replace.

**Tokens.** `grcore_region_token` names a region with a 64-bit id from a
counter that never reissues, unique in its group for the group's life.
`grcore_region_from_token` finds the live region with that id and returns it
with a new reference. A message carries a token from one context to another
instead of a pointer, and a stale token or another group's token is refused.

**External regions.** `grcore_region_create_external` registers memory the
host owns, already usable up to its maximum, at an 8-byte-aligned address.
Nothing is charged (the host's library pays for it), `grow` only publishes a
larger length, and the host's `release` runs once, when the last reference
goes.

**Reservation through the group's region pages.** Reserving address space
and committing it later go through a `GRCORE_RegionPages` (reserve, commit,
release) the group holds. The default provider's group has them built in:
`PROT_NONE` then `mprotect` on POSIX, `MEM_RESERVE` then `MEM_COMMIT` on
Windows. A host with a page provider of its own sets its own with
`grcore_group_set_region_pages`, refused while a region of the group lives.
Without them its group maps each region whole through the provider's `map`,
still charged only for the length it has grown to. A region keeps the pages
it was made with, so changing them later never mixes two backings in one
region.

**Rejected: reserve and commit as new provider members.** Adding them at the
end of `GRCORE_PageProvider` would make every existing positional use of
`GRCORE_PAGE_PROVIDER_INIT` a partial initializer, which
`-Wmissing-field-initializers` refuses under `-Werror` in every library that
builds a provider. A separate struct set on the group leaves those users
alone, and is where the decision is made anyway: the group is what uses the
provider.

### Reaching a region's bytes (RC-11)

Two threads may read and write one region at once, so a plain C access to its
bytes is a data race, which C makes undefined, and the compiler may split,
merge or repeat it. Every access goes through `b/shared.h` instead, and that
module is the only code that touches a region's bytes; an engine, a host
function or another library calls it rather than dereferencing
`grcore_region_data`.

A guest's ordinary access (a typed-array element, a Wasm load or store on
shared memory) is a relaxed access of the element's width: another thread sees
the element's old value or its new one, never a mix, and no other ordering is
promised. That is what ECMA-262's memory model calls an Unordered access on a
shared buffer and what the WebAssembly threads proposal gives a non-atomic
access to shared memory: both forbid a torn read of an aligned element and
promise nothing more. Bulk operations (`TypedArray.prototype.set`,
`copyWithin`, `fill`, `memory.copy`, `memory.fill`) are the same accesses one
element at a time, so they never tear an element either. A copy whose ranges
overlap gives `memmove`'s result, by choosing its direction from the
addresses; a guest that writes the same bytes from another thread during the
copy sees each element come out whole, in an order it cannot rely on, which
is all either specification allows it to see.

The accesses are cutil's fixed-width atomics. Cutil does not build unless the
1, 2 and 4-byte ones are always lock-free. Where the 8-byte ones are not
(32-bit PowerPC), cutil serves them under a lock: they are atomic against each
other, but not against a narrower access to the same bytes, which there can see
or leave half of an 8-byte element. Bounds and alignment are the caller's to check: the
caller has the length it read with acquire ordering and knows the alignment
its language demands, and this is the interpreter's hot path, which a JIT will
replace with the same instructions in line.

The atomic operations (`Atomics.load`, `store`, `add`, `sub`, `and`, `or`,
`xor`, `exchange`, `compareExchange`, and Wasm's atomic loads, stores,
read-modify-writes and `cmpxchg`) are sequentially consistent: there is one
order of all of them that every thread agrees on, which is what both
specifications require of them. Each returns the value the element held
before it, and compare-exchange returns what it found whether or not it
wrote, because that value, not a flag, is what both languages hand back.
`grcore_shared_is_lock_free` gives `Atomics.isLockFree`'s answer: true for 1,
2 and 4 bytes, and for 8 except where those operations take cutil's lock.
Shared memory is offered on such a target like on any other. Waiting on an element and notifying it are the group's wait
table, not this module: a wait has to stop for a pause or a termination of the
waiting context, which only the group can see.

**Rejected: `memcpy` for bulk copies.** It is faster, but it is free to copy a
byte at a time or to read a word twice, so another thread could see half an
element, which both specifications forbid.

## B, part 8: external charges and charges that move (RC-22, RC-32)

Memory a host library holds for a context outside the context's allocator
(a linear memory, a buffer it maps itself) still counts against that
context's budget. `grcore_context_charge_external` puts the bytes on the
context's meter with the same test, in the same atomic step, as an
allocation. Within the budget the charge is made. Past the budget it is
served from the reserve and posts the memory request. Past the reserve it is
refused with `ERR_LIMIT`, nothing is charged, and the refusal is counted.
`grcore_context_release_external` takes bytes off, never more than are
charged. A destroyed context drops its external bytes with its meter.

**A charge that moves.** A buffer transferred from one context to another
keeps its bytes and changes its payer. `grcore_charge_detach` charges the
group's meter and takes the same bytes off the sender, group first, so no
reading sees the bytes charged to no one. It returns a
`GRCORE_InFlightCharge`, a value the caller holds, so the detach allocates
nothing. `grcore_charge_adopt` charges the receiver as an external charge is
charged and takes the bytes off the group. A refused adoption leaves the
charge in flight and unchanged, for the caller to retry elsewhere or drop.
`grcore_charge_drop` takes the bytes off the group when the buffer is freed
in flight, on any thread. Adopt and drop zero the value, so neither runs
twice on it.

**The in-flight hold ignores the group's limit.** The bytes were already
charged; a detach only changes their payer, so refusing it would leave a
transferred buffer with no owner. The group's meter takes the bytes
unconditionally (`grcore_counting_force`): no refusal is counted and no
request is posted. `grcore_group_memory_in_flight` reports the total, and a
group is not destroyed while it is non-zero.

## B, part 9: what holds a group (RC-33)

A group is destroyed by the host once nothing uses it, and destroy refuses
while anything does. `grcore_group_busy` names the first reason in a fixed
order: contexts, referenced ports, bytes charged with `grcore_group_charge`,
live shared regions, bytes in flight between contexts, then the three kinds
of hold. A host library takes a hold (`grcore_group_hold`) for something it
keeps that names the group and must not outlive it: a data block retained
past the context that made it, a program the group's contexts share, a task
posted to run on one of them. Holds are counted per kind with atomics on any
thread, and an unhold with none left is refused rather than wrapping. Destroy
refuses exactly when `grcore_group_busy` is not idle, so the reason the host
reads is the reason destroy acted on. It is a query, and like destroy it
assumes the host has stopped taking new holds.

## B, part 10: type registries (RC-8)

A host type (part 6) is used through a registry: `b/typereg.h`. The host
fills a registry with descriptors, seals it, and attaches it to the contexts
that use its types. A sealed registry never changes, so it is shared across
threads and contexts without a lock, and it belongs to none of them: it is
allocated from the allocator given at create, on no context's meter, and
lives while anything holds a reference.

**Identity is a tuple, never an address.** A type is (registry id,
generation, name, version). Ids come from a process-wide 64-bit counter that
never reissues one, so two registries that each define `point` version 1
define two types, and a type freed and reallocated at the same address is
still a different type. A registry is replaced by its next generation: the
same id and the next generation, filled and sealed afresh. Anything keyed by
the old tuple (an inline cache, a snapshot reference) misses, and nothing
that holds the old generation is disturbed.

**One meaning per name in a context.** A context refuses to attach a
registry that defines a name and version another attached registry defines
with a different table hash (`grcore_host_type_hash`, which covers only
declared metadata). Two registries that agree may both be attached; a
restore resolves a name and version in attach order.

**Affinity.** A registry holding a type that is not thread-safe is bound,
with a compare-and-swap, to the first context that attaches it, and is
refused elsewhere until that context detaches it or is destroyed. The bind is
the last step of an attach, after everything that can fail, so a refused
attach never leaves it bound.

**Pins are released last.** An engine pins a type's registry when the first
instance of a type of it enters the context's heap. A pinned registry cannot
be detached. Context destroy releases pins and attachments after every slot
destructor has run, so a finalizer of the context's heap may still read its
type, even when the host has already dropped its own reference.

**The descriptor is referenced, not copied.** The engine owns its table's
layout, which core does not know, so core keeps the address and requires the
descriptor to stay alive and unchanged while the registry lives. The name is
copied, because the identity hands it out.

## A: the debugger's interfaces (RC-23)

A debugger asks an engine more than a frame walk answers: a value's
children, the breakable places in a source range, a source's text and
version, the logical activation a frame belongs to across `await` and
`yield`, how many frames the engine elided, whether a function is
blackboxed, where a debugger evaluation's own frames begin; and it changes
things: evaluates in a frame, sets a variable, restarts a frame, replaces a
source, arms a break, watches a value's child. A debugger may not include
the heap (AD-2), so it cannot find a child itself. These are therefore one
optional interface the engine names from its descriptor (`a/debug.h`).

The descriptor gains a single trailing member, `debug`, and the interface
states its own size and grows at its end, so the debugger's later needs add
members there without touching the descriptor again. Every member is
optional. Core only dispatches: `grcore_debug_*` finds the member and calls
it with the caller's arguments, answers `GRCORE_ERR_UNSUPPORTED` (a predicate
false, a count zero) for one the engine does not offer, and
`GRCORE_ERR_INVALID` while the guest state cannot be read, for an unknown
engine, or for a frame of another context. Registration refuses an
interface whose size is below its first member or off its alignment; a
descriptor whose size ends before `debug` has no interface whatever lies
past it.

Where a debugger evaluation begins is reported by the engine for now, since
the engine runs it. Whether core marks it with an activation kind of its own,
so the walk knows without asking, is decided with the debugger's
implementation of these interfaces.

## B, part 11: deterministic contexts (RC-15)

A context made with `grcore_options_set_deterministic` behaves as a function
of its program, its fuel and the host's recorded inputs (AD-25). Core's share
is small, because the clocks, the zone and the engine's own effects are not
core's.

- **A host-supplied seed.** Creation is refused unless the group's master
  seed came from `grcore_group_seed`; a seed drawn from the system differs per
  run. `grcore_group_seed_supplied` says which.
- **No shared memory.** A deterministic context is never granted
  `GRCORE_CAPABILITY_SHARED_MEMORY` (part 13): creation refuses the pair. So
  it holds a region alone: it cannot attach one another context holds, and
  no other context can attach one it holds, until it lets go. Another
  thread's writes land at times no fuel count names.
- **No order from an address.** Nothing a guest can observe is ordered by
  an address in core: slots, engines, regions and attached registries are
  kept in registration order. The compiled-code registry is ordered by
  address and is never visible to a guest.
- **The rest is the services'.** `grcore_context_deterministic` tells them.
  The heap then collects and decides weak references at allocation
  thresholds only (runtime-heap's design). An engine requires its clock and
  zone hooks at creation, refuses shared-memory features and host-type
  operations that are not pure, and orders its finalization jobs by
  registration. Core has no clock to virtualize.

## B, part 12: record and replay (RC-16, RC-36, RC-37)

A deterministic context computes the same thing from the same inputs. What
still differs between two runs is what reaches it from outside: the requests
other threads post and the results of host calls. `b/recorder.h` logs both
while a context records and supplies them from the log while one replays, so
a failing run can be repeated exactly, without the host.

**Positions.** A logged event is placed by the fuel used and the innermost
frame's poll identity. A per-poll counter would be finer, but it would add a
store to the poll's fast path, which is one load and one branch; fuel already
separates two polls of a run as long as the engine charges for the work
between them.

**Requests are logged at slow polls.** A request is a bit that stays set
until a handler clears it, and a poll looks at the word only when it is not
zero. So a recording logs, at every slow poll, the postable part of what the
poll saw (everything but fuel, memory and the overflow signal), with its
position. Fuel and memory are derived from the budgets and are derived again
in a replay. A replay must make the poll at a logged position slow, and all
64 bits of the word are taken; it raises the overflow signal, which nothing
reads but the poll, when fuel reaches the next logged position. The poll
settles the signal first. It then delivers the logged requests at that
position, or, finding nothing logged and nothing pending, returns as the fast
path would, with nothing changed. Because a request stays until it is
cleared, what a handler left is in the next record too, so a replay can
demand that what is pending equals the record exactly.

**Posts in a replay.** Posts are ignored, and a leader's time request is not
mirrored into a replaying follower. A terminate still works, because a run
must always be stoppable; the replay then reports that the host terminated it.

**Divergence.** A poll that passes a logged position, finds requests the log
does not have, or a host or engine read that does not match the next record
is a divergence. The run unwinds with `GRCORE_ERR_CORRUPT`, every later poll
does the same, and `grcore_replay_divergence` names the first one. A
divergence raises the overflow signal, because a host read that diverged
returns to an engine that may otherwise reach only fast polls.
`grcore_replay_finish` reports records left over; core cannot know when a
host is done with a context that may run again.

**The stamp.** The first record holds core's version, a build identity, the
engine's name and an identity blob the engine supplies. The build identity is
a SHA-256 of core's sources, headers and Makefile, generated at build time
into a header that is not installed: a log is private to one build, because a
change anywhere in core can move a fuel count. A replay compares every field
byte for byte and refuses a difference as `GRCORE_ERR_UNSUPPORTED`, naming
the field.

**The container.** `GRCLOG\0\1`, a kind, a format version and a producer,
then records of a type, a record version and a length, all little-endian.
A log is read as hostile bytes, whole, before a replay starts, under caps on
its size, a record's size and the record count: `GRCORE_ERR_FORMAT` for
bytes that are not this container, `GRCORE_ERR_CORRUPT` for bytes that break
it, `GRCORE_ERR_LIMIT` past a cap, and `GRCORE_ERR_UNSUPPORTED` for a
well-formed log this build cannot use (another kind, a newer version, another
build). The structure is checked before the stamp, so broken bytes are
corrupt whoever wrote them. A libFuzzer target reads logs and follows them;
its seeds are replayed in `make test`.

**The recorder** keeps its log on an allocator of its own, not on a
context's meter, so recording changes nothing a guest can observe about
memory. A record that would pass a cap, or that the allocator cannot hold,
ends the recording: nothing partial is written, the call is told, and
`grcore_recorder_ended` says so. A replay of what was written diverges where
it stops.

**Snapshots** are refused while a context records or replays, because a
restore would move the position under the log. Replaying to a position is
later work.

**Rejected: logging every poll.** A log of every poll would need the fast path
to count, and would be as long as the run; requests are rare.

## B, part 13: capabilities (RC-13)

Two things a guest may do are not every context's to do: share memory with
another context, and block until another context notifies it (ECMA-262's
`[[CanBlock]]`, false for a browser's main thread). The host grants them
with `grcore_options_set_capabilities` when it creates the context, and
nothing is granted unless it is set there. The set is fixed for the
context's life and anyone may read it with `grcore_context_capabilities`.
An unknown bit is refused, so a host built against a later version cannot
believe it granted something this one does not have.

**What shared memory grants is sharing.** A context without it may still
attach a region, but only alone: it is refused one another context holds,
and while it holds one nobody else may attach it. An ungranted context
keeps a private region (a non-shared wasm memory, say), and a region passed
to it from a granted context cannot become shared with it. A deterministic
context is never granted shared memory, and `grcore_context_create` refuses
the pair whichever was set first; part 11's rule that it holds a region
alone is this rule.

**The right to block** is enforced where blocking happens, in the group's
wait table (part 14), and an engine reads it to decide whether a guest's wait throws.
`grcore_context_wait`, the host's park until a request arrives, is not that
kind of blocking and does not need it.

*Rejected:* refusing every attach without shared memory, which would take a
private region away from a deterministic context that RC-15 already allows
one.

## B, part 14: the wait table (RC-12)

`b/wait.h` is what `Atomics.wait`, `Atomics.notify` and
`Atomics.waitAsync`, and wasm's `memory.atomic.wait32`, `wait64` and
`notify`, reduce to: wait on a region's word if it holds a value, and wake
up to a count of the waiters at a word, oldest first.

**Where waiters live.** Each region keeps its waiters in a queue for each
offset, oldest first, under the region's own mutex. That mutex is the
spec's waiter-list critical section: a wait reads the word and enqueues
inside it, and a notify dequeues inside it, so a store and a notify that land
between the read and the enqueue still find the waiter. A notify sets the
waiter's state before it signals the waiter's port, under the port's mutex,
and the waiter re-checks the state under that mutex before it sleeps again:
no wakeup is lost. The lock order is the region's mutex, then a port's (with
the group's follow lock between them for a stop request; "Waking a follower",
part 2), and nothing takes them the other way. *Rejected:* one table for the group, which
serializes waits on unrelated buffers behind one lock.

**Finding a waiter costs the same however many there are.** A guest decides how
many asynchronous waits it queues, and nobody charges it for the time another
thread's notify spends under the region's mutex. With one queue for the whole
region, N waiters at one word made every notify at any other word walk N nodes,
and N timeouts walked N squared. So the waiters at one offset are a ring, and
the oldest of each ring is in an index by offset; a context's asynchronous waits
are in a second index of the same kind, by token (`src/b/wait_index.c`).

The index is a digital search tree on the key's bits, lowest first. A walk is at
most 64 links whatever the keys are, so a guest that picks its offsets cannot
make it longer, and there is nothing to rebalance. Its links are inside the
nodes, so queuing allocates nothing, which a blocking wait depends on. When the
oldest waiter leaves, the next takes its place in the tree by a swap of
pointers. *Rejected:* a hash table, which needs memory that can be refused when
it grows and has a worst case a guest can aim for; and a balanced tree, which
gives the same bound with much more code. The tests count the nodes each
operation looks at (`GRCORE_WAIT_POINT_VISITED`), not time.

**Blocking.** A wait needs the right to block (part 13). Its node is the
context's own, embedded, so waiting never allocates and a context has one
wait at a time. The context is parked while it blocks on its port's
condition, so any request posted to it wakes it, as one wakes
`grcore_context_wait`. That ends the wait with `GRCORE_WAIT_REQUEST`, and
the node stays queued: the engine polls, and if the poll pauses, a notify
that arrives while it is paused takes the node off the queue and is counted.
`grcore_wait_continue` then answers "ok" at once, or blocks again. A run
that ends other than paused gives the place up, as does
`grcore_wait_abandon` (an engine unwinding) and destroying the context. While
a wait is interrupted the context cannot detach that region or be
snapshotted. A terminate therefore stops an agent blocked with no timeout:
the wait returns, the poll unwinds, the run ends, and the place goes.

**Asynchronous waits** allocate a node from the group's allocator, holding a
reference to the region. A notify moves it to its port's resolved list and
posts the request kind the engine chose. The engine's handler takes resolved
tokens; its own timers end one with `grcore_wait_async_cancel`, which says
whether a notify came first. The resolved list belongs to the port, not the
context, because a notify can take a node off the queue just as its context
is destroyed: the port outlives both, and frees what nobody took.

**Who notified it.** `Atomics.notify` settles the waiters of its own agent
inside the call and another agent's by a job. An engine cannot work out which
of its resolved tokens its own notify took by counting them. With the queue
[A1, B, A2], where A1 and A2 are context A's and B another context's, a foreign
notify of one may take A1 just before A's own notify of two takes B and A2: A's
call answers two, and two of A's tokens are resolved, but only A2 is its own. So
the notify writes on the node, in the region's critical section and before the
mark, whether the notifying context is the node's own (the same port), and
`grcore_wait_async_take_from` reports it. The flag is part of the take's logged
answer, in a bit of the value that was already logged.

**Notify** comes from any thread (`grcore_region_notify`, for a host), or
from a guest through `grcore_wait_notify`, which is logged.

**Record and replay.** A deterministic context holds a region only alone,
but how its timed wait ended still depends on the clock, and its
asynchronous waits can be resolved by the host. So while recording, every
answer a guest is given (a wait's and a continue's outcome, a notify's
count, an asynchronous wait's outcome and token, a take, a cancel) is
logged as an engine record under core's key `grcore.wait`, with no change
to the log's format. A replay answers from the log without touching a
queue or the clock, and an operation the log does not have there is a
divergence.

**Forced interleavings.** Four of the table's guarantees hold only in one
order of two threads' steps: a notify marks a node before it signals the
waiter's port, a word is compared and the node queued in one critical
section, a notify that lands between a timeout and its dequeue counts the
waiter, which is then told "ok", and a waiter that sees the mark before the
signal does not return until the notify is done with its node and port (it
passes through the region's mutex, which the notify holds). A stress test reaches the wrong order
only by chance, so a defect there would pass some runs. The wait table
therefore has six interleaving points (`src/b/wait_internal.h`): after the
compare, after a notify's mark, after its signal, before a waiter sleeps, after it stops
sleeping, and before a timed-out waiter dequeues itself. Each calls a hook
that is null unless a test sets it. The library is built with hidden
visibility, so the hook is not exported. A program that links the archive,
as core's tests do, can set it and hold one thread there to force the order
every time. Each point costs one load and an untaken branch.

## Word sizes and byte orders

The library builds and its tests pass on a 32-bit little-endian target (i686), a 64-bit
big-endian one (s390x) and AArch64, as well as x86-64. Three things follow from the word size.
Every 64-bit word an `__atomic` builtin touches (the request word, the meters and budgets, the
code pages' counters) is 8-aligned, because an `int64_t` is only 4-aligned on i686 and an atomic
access to a word that straddles a cache line is not atomic; and `GRCORE_CodeLocation`'s `value`
is 8-aligned so that the struct is 24 bytes everywhere. A compiled frame is a native frame of a
64-bit emitter (an 8-byte base word, an 8-byte return address, 8-byte slots), and the tests that
build one by hand skip where a pointer is not 8 bytes, because no emitter exists there: the
walk itself reads pointer-sized words.

## Benchmarks

Every library ships a benchmark harness from its first commit (AD-26). This
one holds a calibration case, fixed integer work that touches no library
code, so that a figure from a real case can be read against the machine it
was taken on, and nineteen real cases, eighteen operations and one whole validation,
`codemeta-validate`. The operations are: creating and destroying a context, a
counting malloc/free pair, a keyed slot lookup, the poll's fast path, the
poll's slow path through four handlers (one in each phase), a post to a port, a push
and pop of a guest frame, the engine-aware poll's fast path, a walk of
sixteen frames at a pause (reported per frame read), an activation record
entered and left (a NATIVE one with a C segment, and, as `activation-jit`, a
JIT one with none over eight registered code ranges, which is what an engine's
entry to compiled code is, and `activation-jit-retire`, the same with a range
retired every 64 pairs), a fuel scope opened, charged and closed, the enumeration of the
roots of sixteen frames (reported per frame), a snapshot taken of a context
holding one 8 KiB blob (and released), the restore of it, and one profiler sample
at depth one and at depth thirty-two (a request posted, then the poll that takes
it). `codemeta-validate` is the nineteenth: it validates a code-metadata
table of 100 sites with 1,000 live slots and 1,000 derived pointers each, and
one of 20,000 sites of 20,000 functions; its unit is one validation of both.

No budget is asserted, so nothing fails if a figure moves; the rule (AD-26) is
that a budget is recorded once a first measurement of a real case exists, and these are
those measurements. They were taken with `make bench` on an Intel Core 7 150U
(12 threads), gcc 14.2.0 `-O2 -g`, release, `-std=c17`, best of seven repeats,
on 2026-10-05, against runtime-core `e1f0bd6` with this change. The machine was
not idle: other builds held the load average between 4.6 and 6.3
throughout, which is why the calibration case reads 1.73 ns a step here where
runtime-jit and lang-tang recorded 1.1 to 1.4 on the same machine, and why the
median of a few cases (keyed lookup, roots) sits well above the best. Read a
figure against the calibration beside it, and re-measure on a quiet machine
before treating any of them as a budget.

The call-heavy cases (`fib(15)` and `fib(22)` interpreted and compiled, library
calls, template calls) are not here: they need an engine, and they are recorded
once, with their instrument, machine, compiler, flags and date, in lang-tang's
`design.md` ("Calls, measured"). The cost of the core's part of a compiled call (a
guest frame pushed and popped, an activation record entered and left, the poll)
is the `stack-pushpop` and `activation` rows above.

The cost of a rebuild that converts raw values (`grcore_compiled_rebuild` with floats live) has no case of its own here: it needs an engine descriptor with a conversion and compiled code at a site. What exists is lang-tang's figure for the whole of a compiled function's exit at a float return, measured in `lang-tang`'s `design.md` ("Floats, measured"): entering compiled code, the exit, the rebuild of the live raw values (two there, counted by `values_boxed`) and the interpreter finishing the instruction cost about 230 ns on every call, over the same function without the exit (a 32-thread x86-64 build box, `return` of a float, calls 10 on at one loop iteration). The rebuild's share of that was not measured separately. No `rebuild-1` or `rebuild-8` case was added.

`activation-jit` and `activation-jit-retire` were added on 2026-10-20 and have
no time in this table, which is one run of 2026-10-05; their instruction counts,
before and after the cheaper record, are in "A, part 2" above.

| Case | Best of seven | Unit |
| --- | --- | --- |
| calibration | 1.73 ns | one xorshift step |
| ctx-create | 104 ns | a context created and destroyed in a group |
| count-malloc | 30.8 ns | a counting malloc and free pair |
| keyed-lookup | 4.0 ns | `grcore_context_slot` for a registered key |
| poll-fast | 1.54 ns | the poll with nothing pending |
| poll-slow-4 | 104 ns | the poll through four handlers, one in each phase |
| port-post | 17.1 ns | a post to a port |
| stack-pushpop | 26.6 ns | a guest frame pushed and popped |
| stack-poll | 7.87 ns | the engine-aware poll's fast path |
| frame-walk | 31.0 ns | one frame read, in a walk of sixteen at a pause |
| activation | 27.2 ns | an activation record entered and left |
| fuel-scope | 51.5 ns | a fuel scope opened, charged and closed |
| roots-16 | 12.9 ns | one frame, in an enumeration of the roots of sixteen |
| snapshot-take | 318 ns | a snapshot of a context holding one 8 KiB blob, and its release |
| snapshot-restore | 267 ns | the restore of that snapshot |
| profile-sample-1 | 169 ns | one sample at depth one |
| profile-sample-32 | 1.66 us | one sample at depth thirty-two |
| codemeta-validate | 1.82 ms | one validation of both tables above |

## Mixed-engine boundary continuations

Story 12 adds a boundary record on the guest stack containing caller and callee
engine IDs, an opaque instance token, resumability state, and optional foreign
exception origin/identity. References use integer tokens; runtime-core neither
stores nor dereferences a language heap pointer. A resumable boundary activation
keeps its record across a pause and resumes through the engine's continuation
entry. Ordinary nested activations keep the existing limit-unwind behavior.
Owners are responsible for token validation, roots, and relocation. The
runtime-core unit fixture verifies pause/resume, identity preservation, and
ordinary nested limit unwind independently of either engine.

## Continuous integration

`core` gets compress-style CI from the start (AD-16): both compilers,
ASan+UBSan, ThreadSanitizer, Valgrind, the gates and their self-test, a
coverage floor of 80, and MSYS2 on Windows. ThreadSanitizer now checks the
ownership hand-off between threads, concurrent posters, a post racing the
context's destruction, a watchdog stopping a running guest, and a paused
context resumed on another thread.
