# Ghoti.io Runtime-core

The shared base for running untrusted or long-running code from C: limits on
time, memory and call depth, and a way to pause a run, inspect it, and continue
it later, even on another thread. The Ghoti.io language engines are built on it.

**Want to run scripts?** Start with
[Lang-tang](https://github.com/Ghoti-io/lang-tang) (templates and scripts) or
[Lang-wasm](https://github.com/Ghoti-io/lang-wasm) (WebAssembly). This library
has no language in it. You will meet a few of its headers there, for setting
limits. Read on if you want more control over those limits, or if you are
building a language of your own.

It is written in C17, works from C++, and is part of the
[Ghoti.io suite](https://github.com/Ghoti-io/suite).

**Contents:** [How the runtime libraries fit together](#how-the-runtime-libraries-fit-together) · [A first look](#a-first-look) · [Get it](#get-it) · [What's in the box](#whats-in-the-box) · [More examples](#more-examples) · [Good to know](#good-to-know) · [Learn more](#learn-more) · [Platforms](#platforms-and-status) · [Working on Runtime-core](#working-on-runtime-core)

## How the runtime libraries fit together

| Library | What it adds to a language |
| --- | --- |
| **Runtime-core** (this one) | Limits, pausing, and the stack of calls a program is in. The other three need it. |
| [Runtime-heap](https://github.com/Ghoti-io/runtime-heap) | Memory for the program's values, with garbage collection |
| [Runtime-jit](https://github.com/Ghoti-io/runtime-jit) | Turning busy functions into machine code |
| [Runtime-debug](https://github.com/Ghoti-io/runtime-debug) | Breakpoints, stepping and looking at variables |

A language needs Runtime-core and can use any of the others. None of them knows
which language it is serving.

## A first look

Code that runs under Runtime-core is a C function that *polls*: at every step it
asks whether to go on. This program, `show.c`, runs a counting loop with a small
time allowance, called fuel. The loop pauses when the fuel is gone, gets more,
and finishes.

```c
#include <ghoti.io/runtime-core/runtime-core.h>
#include <stdio.h>

typedef struct {
  int next;  // Where to carry on from after a pause.
  int sum;
} Loop;

static GRCORE_Step add_numbers(GRCORE_Context * context, void * state) {
  Loop * loop = state;
  while (loop->next <= 100) {
    grcore_context_charge_fuel(context, 1);
    switch (GRCORE_POLL(context)) {
      case GRCORE_VERDICT_PAUSE: return GRCORE_STEP_PAUSED;
      case GRCORE_VERDICT_UNWIND: return GRCORE_STEP_UNWOUND;
      default: break;
    }
    loop->sum += loop->next++;
  }
  return GRCORE_STEP_FINISHED;
}

int main(void) {
  GRCORE_Options * options = NULL;
  GRCORE_Group * group = NULL;
  GRCORE_Context * context = NULL;
  Loop loop = {.next = 1};
  GRCORE_Outcome outcome;
  int status = 1;

  if (grcore_options_create(NULL, &options) != GRCORE_OK
      || grcore_options_set_fuel(options, 60) != GRCORE_OK
      || grcore_group_create(NULL, NULL, &group) != GRCORE_OK
      || grcore_context_create(group, options, &context) != GRCORE_OK) {
    goto done;
  }

  GRCORE_Result result = grcore_run(context, add_numbers, &loop, &outcome);
  if (result == GRCORE_OK && outcome == GRCORE_OUTCOME_PAUSED) {
    printf("paused before adding %d\n", loop.next);
    grcore_context_set_fuel(context, GRCORE_UNLIMITED);
    result = grcore_resume(context, &outcome);
  }
  if (result == GRCORE_OK && outcome == GRCORE_OUTCOME_FINISHED) {
    printf("the sum is %d\n", loop.sum);
    status = 0;
  }

done:
  if (context) {
    grcore_context_destroy(context);
  }
  if (group) {
    grcore_group_destroy(group);
  }
  grcore_options_destroy(options);
  return status;
}
```

It prints:

```
paused before adding 61
the sum is 5050
```

A language engine supplies its own function in place of `add_numbers()`. In
Lang-tang it is `gltang_execution_entry()`.

## Get it

Runtime-core comes with the Ghoti.io suite. Follow the
[suite's instructions](https://github.com/Ghoti-io/suite) to build and install
the libraries, then compile your program with:

```bash
cc -o show show.c $(pkg-config --cflags --libs ghoti.io-runtime-core-0)
```

The suite's "Use a library in your program" section covers the setup this
command needs.

## What's in the box

`<ghoti.io/runtime-core/runtime-core.h>` includes everything.

### For programs that run a language

| I want to... | Header |
| --- | --- |
| Set limits on fuel, memory and call depth | [`b/options.h`](include/ghoti.io/runtime-core/b/options.h) |
| Create a context, or hand it to another thread | [`b/context.h`](include/ghoti.io/runtime-core/b/context.h), and [`b/group.h`](include/ghoti.io/runtime-core/b/group.h) for the group it lives in |
| Run, resume, and see why a run paused | [`b/run.h`](include/ghoti.io/runtime-core/b/run.h) |
| See what has been used, or raise a limit | [`b/budget.h`](include/ghoti.io/runtime-core/b/budget.h) |
| Stop or pause a run from another thread | [`b/request.h`](include/ghoti.io/runtime-core/b/request.h) |
| Save a paused run and start copies of it | [`b/snapshot.h`](include/ghoti.io/runtime-core/b/snapshot.h) |
| Find out where a program spends its time | [`b/profile.h`](include/ghoti.io/runtime-core/b/profile.h) |
| Make random numbers repeatable | [`b/seeds.h`](include/ghoti.io/runtime-core/b/seeds.h) |
| Record a run and play it back | [`b/recorder.h`](include/ghoti.io/runtime-core/b/recorder.h) |

### For people building a language

| I want to... | Header |
| --- | --- |
| Poll, and react to a request | [`b/poll.h`](include/ghoti.io/runtime-core/b/poll.h) |
| Keep the program's calls where they can be paused and read | [`a/stack.h`](include/ghoti.io/runtime-core/a/stack.h) |
| Describe my language's calls and variables to a debugger or collector | [`a/engine.h`](include/ghoti.io/runtime-core/a/engine.h) |
| Read the calls of a paused program | [`a/frame.h`](include/ghoti.io/runtime-core/a/frame.h) |
| Attach my own data to a context | [`b/key.h`](include/ghoti.io/runtime-core/b/key.h) |
| Tell a garbage collector where my values are | [`b/roots.h`](include/ghoti.io/runtime-core/b/roots.h) |
| Give one call its own limit | [`a/budget_scope.h`](include/ghoti.io/runtime-core/a/budget_scope.h) |
| Let a C function call back into the language | [`a/call_request.h`](include/ghoti.io/runtime-core/a/call_request.h), [`a/continuation.h`](include/ghoti.io/runtime-core/a/continuation.h) |
| Pass a value between two languages | [`b/handles.h`](include/ghoti.io/runtime-core/b/handles.h), [`a/boundary.h`](include/ghoti.io/runtime-core/a/boundary.h) |
| Share memory between programs on several threads | [`b/region.h`](include/ghoti.io/runtime-core/b/region.h), [`b/shared.h`](include/ghoti.io/runtime-core/b/shared.h), [`b/wait.h`](include/ghoti.io/runtime-core/b/wait.h) |

The rest of [`a/`](include/ghoti.io/runtime-core/a) is what a machine-code
compiler needs, and is mostly used through Runtime-jit.

## More examples

### Stop a run from another thread

A *port* is the one thing another thread may use on a running context. This
fragment is a watchdog:

```c
#include <ghoti.io/runtime-core/runtime-core.h>

// On the thread that owns the context, before the run:
GRCORE_Port * make_port(GRCORE_Context * context) {
  GRCORE_Port * port = NULL;
  return grcore_context_port(context, &port) == GRCORE_OK ? port : NULL;
}

// On any thread, once the run has taken too long:
void stop(GRCORE_Port * port) {
  grcore_port_post(port, GRCORE_REQUEST_TERMINATE);
}
```

The run ends at its next poll, and `grcore_run()` returns `GRCORE_ERR_LIMIT`.
Post `GRCORE_REQUEST_INTERRUPT` instead to pause it. Give the port back with
`grcore_port_release()`. It stays safe to use after the context is gone.

The [`examples/`](examples/README.md) directory has complete programs for
resuming on another thread, reading a paused program's calls, snapshots and
profiling.

## Good to know

- **Nothing is limited until you set a limit.** Every budget starts out
  unlimited.
- **Limits only work if the code polls.** The language engines in the suite poll
  for you. A C function of yours that loops for a long time has to call
  `grcore_runtime_poll()` itself.
- **Running out of fuel or memory pauses by default.** `grcore_run()` returns
  `GRCORE_OK` and the outcome says paused. An engine can choose to end the run
  instead, as Lang-wasm does.
- **A pause does not keep C function calls.** The function returns, and
  `grcore_resume()` calls it again, so it must save its place first.
- **One thread owns a context at a time.** To move it, call
  `grcore_context_release()` on the old thread and `grcore_context_acquire()` on
  the new one, while it is not running.
- **Destroy contexts before their group.** `grcore_group_destroy()` refuses while
  the group still has one.

## Learn more

- [Design](documentation/design.md): how it works and why.
- [Code pages](documentation/code-pages.md): limiting the memory used by
  machine code.

For the full reference, run `make docs` and open `docs/html/index.html`.

## Platforms and status

Runtime-core has not had its first release, so its API can still change. Headers
marked `@stability stable` (those in `b/` and at the top level) are meant to
change less than those marked `free` (those in `a/`).

| Platform | State |
| --- | --- |
| Linux on x86-64 | The main platform |
| Linux on arm64 | Tested |
| Windows on x86-64 | Built with MinGW and tested under Wine, not on a real Windows machine |
| macOS | No test results |

## Working on Runtime-core

Runtime-core needs only [CUtil](https://github.com/Ghoti-io/cutil), which the
suite installs for you. The tests also need
[GoogleTest](https://github.com/google/googletest), and the fuzzers need Clang.

From the directory that holds `suite/` and `libs/`, after a local install:

```bash
export PKG_CONFIG_PATH="$PWD/.local/share/pkgconfig"
make -C libs/runtime-core test PREFIX="$PWD/.local"
```

| Command | What it does |
| --- | --- |
| `make test` | Runs the tests, the examples and the build checks |
| `make examples` | Builds and runs the examples |
| `make test-asan` | Runs the tests with memory and undefined-behavior checks |
| `make test-tsan` | Runs them with a data-race checker |
| `make bench` | Runs the benchmarks |
| `make help` | Lists everything else |

## License

LGPL-3.0-only. See [COPYING.LESSER](COPYING.LESSER) for the license, and
[COPYING](COPYING) for the GPL text it is written as additional permissions
on top of.

Contributions are not being accepted at this time; see
[CONTRIBUTING.md](CONTRIBUTING.md) for what is useful instead.
