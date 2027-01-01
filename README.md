# libverb-s3

A C++ library for **S3 over RDMA**: it uploads and downloads S3 objects with the payload moving by RDMA instead of
TCP. It is the part of [verb-s3](https://github.com/blakegolliher/verb-s3) that does the transfers, without the
command line.

You don't need CUDA or a GPU. The library works directly on `libibverbs` and `libmlx5`.

## Status

This is an early version. The command-line tool verb-s3 is built on it, and has it as a git submodule. But it has **no
interface that stays the same yet**:

- What a program uses today are the C++ classes that verb-s3 uses, too. They can change with every commit.
- Nothing gets installed. The build makes a static library, `libverb-s3.a`, and the tests.
- A C interface for other languages is the next step. It isn't here yet.

## What is in it

| Part | Start reading at | What it does |
|---|---|---|
| RDMA | `src/rdma.h`, `src/nic.h`, `src/route.h`, `src/protocol.h` | Finds the NICs, opens a DC target on each, registers buffers and describes them in a token |
| Proof of arrival | `src/arrival.h`, `src/buffer.h`, `src/slot_buffer.h` | Notices data that never arrived, and keeps the buffer of a failed request away from the next one |
| S3 over HTTP | `src/s3_config.h`, `src/s3_connection.h`, `src/signing.h`, `src/answer.h` | Signs and sends requests with libcurl, and decides what an answer proves |
| Engine | `src/session.h`, `src/plan.h`, `src/engine.h`, `src/source.h` | Runs many requests at a time on several threads, with retries and an early end |
| Buffers of the program | `src/program_buffer.h` | Lets a program keep the memory that a request moves its data to or from |
| S3 operations | `src/s3_operations.h`, `src/multipart.h`, `src/range.h` | Lists, asks about and deletes objects, and starts and completes multipart uploads |

A program fills in `SessionSettings` and creates a `Session`, which chooses the NICs and opens them. It asks the
session for a `BufferPlan`, creates an `Engine` with it, and gives the engine a `Source`. The source hands out the
requests one by one, and learns what became of each. `tests/session_test.cc` does all of that in
`EngineOfASessionMovesAllDataByRdma`.

The payload of a request lies in a buffer of the engine, and the source copies it there or from there. A task can name
a `ProgramBuffer` instead, which the program creates and keeps. Then the server reads or writes that memory itself, and
nothing is copied: a download is where the program wants it, for as long as it keeps the buffer.
`tests/program_buffer_test.cc` shows that, and what happens to such a buffer after a failed request.

The library prints nothing and installs no signal handlers. It tells the program what it has to say through `Notes`
(`src/notes.h`) and how far a run is through `RunProgress` (`src/run_progress.h`), and it ends its work early for the
flag that the program names (`EngineConfig::interrupt`).

## How it works

The client registers a memory buffer with the RDMA NIC and gets a token that describes it. It then sends an ordinary
signed S3 request with that token in a header and **no payload**. The *server* performs the RDMA operation on the
client's memory: RDMA READ for an upload, RDMA WRITE for a download. The client's CPU doesn't copy the data.

```
  client                                             object store
    |  PUT /bucket/key   x-amz-rdma-token: ...   (TCP)    |
    |---------------------------------------------------->|
    |  <==============  RDMA READ of the buffer  ======== |
    |  200 OK            x-amz-rdma-reply: 200    (TCP)   |
    |<----------------------------------------------------|
```

PutObject, UploadPart and GetObject (including ranges) use RDMA. Everything else is plain HTTP. So is a transfer of an
empty object, because it has no data that RDMA could move.

### The protocol

It is the protocol that NVIDIA introduced with cuObject, and that several object stores support. Published
descriptions:

- NVIDIA, [Technical Specifications and Protocols](https://docs.nvidia.com/gpudirect-storage/cuobject/technical-specifications-and-protocols.html):
  the flow of a request, the headers, and the DC transport
- SeaweedFS, [Protocol & Configuration Reference](https://seaweedfs.com/docs/reference/s3_rdma/): the fields of the
  token, the reply headers, and the direction of the transfers

The S3 client and the token code were written from these descriptions and from AWS's documentation of
[Signature Version 4](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html). Where
they leave a detail open, such as the width of the token's fields, the library does what existing clients do.

The library contains no code by NVIDIA, and is **not affiliated with or endorsed by NVIDIA**.

## What counts as success

**The server's word is not enough.** The library accepts an RDMA transfer only if

- the response has `x-amz-rdma-reply` 200, 204 or 206. A server that doesn't know RDMA ignores the token, sees an
  empty PUT and answers `200 OK` with an ETag. The result is an empty object that looks like a success.
- `x-amz-rdma-bytes-transferred` is exactly the size of the request. For uploads the server may leave it out.
- for downloads, **something was written everywhere in the buffer**. When the server's RDMA WRITE fails, it can still
  report success and the full byte count; tests that provoke such failures showed that. So the library stamps the
  buffer before the request, with 8 random bytes at every 1008th byte and at its end. Afterwards, no stamp may be
  left. That finds every gap of 1 KiB or more, which is the smallest packet that RDMA can lose with a common MTU.

The stamps are no checksum. They can't find wrong data, a gap that fits between two of them, or a missing end of less
than 8 bytes. Only comparing the content can show that a download is right.

Three more rules follow from the same thought:

- A buffer of a failed request is never used again, because the server might still access it. Deregistering alone
  isn't safe: the NIC tends to give the next registration the same key, which makes the old token valid again. The
  library moves to a new address, and leaves the old one without access rights until the process ends.
- The HTTP requests and the RDMA data of a connection use the same NIC, because only then does the reply arrive
  after the data. So every connection is bound to the address of its NIC.
- The library never falls back to TCP on its own. A program chooses the transport, and gets an error if RDMA doesn't
  work.

## Requirements

- **x86_64 Linux**
- **A ConnectX-5 or later NIC**, which has the DC transport, with RoCE v2 and an IPv4 address
- **The RDMA packages of your distribution**: `dnf install rdma-core libibverbs` or `apt install ibverbs-providers`.
  The library loads them when it needs RDMA, and isn't linked to them.
- **Enough locked memory** for the buffers (`ulimit -l`). Every NIC locks the buffers once more.
- **An object store with S3 over RDMA** that accepts the `x-amz-rdma-token` header, enabled for the bucket, and a
  network set up for RoCE. Client and server must use the same MTU.

## Build and test

This needs GCC 11 or a later version, CMake 3.20, and the development packages of libcurl, OpenSSL and libibverbs
(`libcurl4-openssl-dev libssl-dev libibverbs-dev` on Ubuntu).

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure -j8   # needs no NIC and no bucket
```

The tests run against a store and NICs that are part of the tests. They say nothing about how real NICs behave. Tests
on real hardware are those of verb-s3, which is built on this library: `buffers_test`, which is about the buffers that
a program keeps, `faults_test`, `revoked_test` and `soak_test` there. This repository has none of its own yet.

`CONTRIBUTING.md` describes how the code is organized, formatted and checked.

## Use it in another CMake project

Have this repository as a directory of yours, for example as a git submodule, and link the target `libverb-s3`:

```cmake
add_subdirectory(libverb-s3)
target_link_libraries(my_program PRIVATE libverb-s3)
```

- Your project decides about the build type and the flags of the compiler. For a part of a shared library, set
  `CMAKE_POSITION_INDEPENDENT_CODE` before `add_subdirectory`.
- If your project has the targets `CURL::libcurl` and `OpenSSL::Crypto` by then, the library uses these. Otherwise it
  looks for the installed packages.
- The names of all targets start with `libverb-s3`.
- The tests are built only if `LIBVERB_S3_BUILD_TESTS` is on. Then there is also `libverb-s3-test-support`, with the
  stand-ins for the store and the NIC and a small test framework with its `main()`, for tests of your own.
  `libverb-s3-failures` makes calls to the system and to libcurl fail. With a static libcurl, turn
  `LIBVERB_S3_BUILD_FAILURE_TESTS` off, which leaves out that target and the test that needs it.

`tests/outside_project/` is a small project that does this.

## Limits

- InfiniBand and IPv6 don't work, only RoCE v2 with IPv4. Only x86_64 is tested, arm64 is not.
- A program can keep buffers, but the library has to make them: memory from elsewhere can't be registered. A request
  uses one buffer from its start, so an object that moves in several requests ends up in several buffers. No GPU
  memory.
- Memory that a server could still access stays reserved until the process ends. A process that calls `fork()` while
  an engine exists is not supported.
- Errors are C++ exceptions with a text for a person. There are no codes that a program could tell apart.
- On a bonded NIC the library opens a single DC target, so uploads may use only one of the ports. Not tested.

## License

Copyright (C) 2026 Blake Golliher ([blakegolliher](https://github.com/blakegolliher)).
Licensed under the [BSD 3-Clause License](LICENSE), so that programs with any license can use it. The command-line
tool verb-s3 has the same license.

A program that uses the library also needs libcurl and OpenSSL, which have their own licenses.

NVIDIA, ConnectX, cuObject and CUDA are trademarks of NVIDIA Corporation.
