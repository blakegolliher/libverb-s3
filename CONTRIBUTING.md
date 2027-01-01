# Contributing

## Where things are

| Directory | Contents |
|---|---|
| `src/` | The library. The first comment in each header says what the file is for. |
| `tests/*_test.cc` | Tests of single parts. |
| `tests/support/` | What these tests share, such as the stand-ins for the NIC and the store. The tests of verb-s3 use it, too. |
| `tests/outside_project/` | A project that has the library as a subdirectory. One of the tests builds it. |
| `scripts/` | Tools for the work on the code: they format and check. |

A program describes its work as a `Source`, which the `Engine` gives to its workers. A worker has several slots. Each
has one buffer and one request at a time. A `Session` chooses the NICs and opens them before that.

## Before you commit

```bash
pip install -r scripts/requirements.txt   # the programs that the two scripts run; needs Python 3.11
scripts/format.sh                         # changes the layout; --check only looks
cmake -S . -B build && cmake --build build -j
scripts/lint.sh build                     # checks the rules of the style guides
ctest --test-dir build --output-on-failure -j8
```

`.github/workflows/build.yml` runs the same for every push, and the tests again with the address, undefined behavior
and thread sanitizers. Nothing may be left: no warning, no finding, no skipped test. There is one exception:
`memory_limits_test` can skip a part of its work where the system lets only root enter a user namespace. The workflow
runs that test once more as root.

A change in behavior needs a test that fails without it. If programs that use the library can see the change, the
README needs it too.

## Style

The code follows the style guides of Google for [C++](https://google.github.io/styleguide/cppguide.html) and
[shell](https://google.github.io/styleguide/shellguide.html). These are the exceptions, and there are no others.

### Exceptions

The guide advises against C++ exceptions, mainly because old code isn't ready for them. There is no old code here, and
almost every error ends the work at hand. So the library uses them, with these rules:

- There are three: `Error` with a text for a person, `Interrupted` if the flag was set that ends the work early, and
  `OutcomeUnknown` if nobody can say whether a write took place. The last two are kinds of `Error`. The standard
  library adds its own, such as `std::bad_alloc`.
- They are for what ends the work at hand. An expected outcome is a return value: a `std::optional`, or the
  `S3Response` that a retry looks at. The tests have one more, `Skipped`, which only their framework sees.
- Functions that can throw say so in the comment at their declaration.
- None leaves a thread. The threads of the engine hand them to `RunState::Contain()`, and `Engine::Run()` throws the
  first one again when all threads have ended.
- None goes through a C library. The callbacks of libcurl catch them, and `S3Connection` reports them later.
- No destructor throws. What has to be released has an owner whose destructor does that.
- `noexcept` marks functions that an exception must not leave, because a thread, a C library or a cleanup is behind
  them. The guide wants it mainly for speed.

### Smaller exceptions

- **Sizes and counts are unsigned** (`size_t`, `uint64_t`), although the guide prefers signed numbers. They come from
  and go to interfaces that want it so: the standard library, POSIX, libcurl and the RDMA libraries.
- **Texts are made with `StrFormat()`**, which the compiler checks like `printf`. The guide prefers
  `absl::StrFormat`, but Abseil would be the largest dependency for the smallest gain.
- **The library prints nothing.** It gives what it has to say to `Notes` (`src/notes.h`), and how far a run is to
  `RunProgress` (`src/run_progress.h`). The program that uses it decides where that goes.
- **`long`** occurs once, as `CurlLong`, because libcurl takes the values of its options that way.
- **Extensions of the compiler and the linker.** The library uses one: the attribute `gnu::format`, which makes the
  compiler check the arguments of `StrFormat()`. The tests replace functions to make them fail or to do without a NIC:
  those of the system with names like `__wrap_` and `__real_`, and with `__asm__` in `tests/support/failures.cc`,
  `bind()` with `dlsym()` in `tests/route_test.cc`, and three of the library with `--allow-multiple-definition` in
  `tests/session_test.cc`.
- **Global state.** The library has no global variable that changes, and it does nothing to the process that it wasn't
  asked for: it installs no signal handlers, it ends its work early only for the flag that the configuration of an
  engine names, and a session changes the CPUs of its thread only if its settings ask for that. Two functions keep
  something that changes between their calls: the next stamp (`src/arrival.cc`), and the buffers that the server could
  still access (`src/buffer.cc`). Two more do something only once: they load the RDMA libraries
  (`src/verbs_loader.cc`) and initialize libcurl (`src/s3_connection.cc`). In the tests, what replaces a function or is
  called through a plain pointer has global state, because there is no object that could hold it. So does their
  framework, with the list of the tests and the number of failures.
- **The tests have their own small framework** (`tests/support/testing.h`), so that building them needs nothing that
  the library doesn't need. `TEST` and those that start with `EXPECT` are the only macros.
- **Some shell scripts have more than 100 lines.** They mostly start other programs and look at the results, for which a
  shell needs less code than any other language.
- **Markdown, CMake and YAML** have lines of up to 120 columns. Google has no guide for the last two. Tables, addresses
  and the output of programs can be longer.

## Rules for the RDMA code

- A buffer that was in a failed request is never used again, and its address never gets registered again. The server can
  still access it. `SlotBuffer` and `TransferBuffer` take care of that.
- The library never falls back to TCP on its own.
- Success is what the reply and the buffer prove, and not what the status alone says.
- The code comes from the published descriptions in the README. Don't add code by NVIDIA, or anything that was learned
  by taking NVIDIA's libraries apart.
