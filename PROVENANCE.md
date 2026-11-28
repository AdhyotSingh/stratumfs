# Provenance

## Origin

StratumFS began as Project 5 of CS 537 (Introduction to Operating Systems) at
the University of Wisconsin–Madison, Fall 2026. The assignment was to build
a crash-consistent FUSE file system on top of a course-provided emulator of a
fictional append-only storage device.

The assignment's device specification defined the storage constraints this
project still follows:

* append-only, immutable blocks of at most 64 KiB;
* device-assigned block offsets;
* whole-block reads;
* write operations that sometimes fail.

The course staff also supplied the device emulator, a CRC-32 helper, test
harnesses, and the assignment instructions and rubric.

## What came from the coursework

Written by the author for the assignment and carried into this repository:

| Coursework file | StratumFS file | Changes |
|---|---|---|
| File system implementation | `src/*.c` | Ported to the new device API; renamed; `--sync` power-loss mode; argument and error handling in `main`. Since Milestone 3 split into modules ([docs/architecture.md](docs/architecture.md)) and extended |
| In-process crash-boundary test | `tests/fs_test.c` | Uses device-level crash injection instead of wrapping the write call with a macro; adds torn-append crashes; checks that the old or new state is recovered as expected at every boundary |
| Measurement script | `bench/measure.py` | Renamed paths and environment variables; records the platform |

The core design originated in the coursework: copy-on-write DATA chunks,
full metadata snapshots published by a single COMMIT, and the
committed-root pointer in every staged block that makes recovery
history-independent.

## What is not included

None of the course-provided material is in this repository:

* the device emulator and its header;
* the CRC-32 helper;
* the course test harnesses (FUSE script, randomized crash test, emulator tests);
* the assignment instructions, rubric and device manual;
* the design report written for the submission, and its measurements.

## Independent work

* **Storage backend.** `device/strand.c` and `device/strand.h` are a new
  implementation written for StratumFS. They share no code with the course
  emulator, and they use their own documented on-disk format
  ([docs/device.md](docs/device.md)): checksummed frames bound to their
  offsets, end-of-file discovery of the newest block, deterministic fault and
  crash injection, an explicit sync primitive, and single-writer locking. The
  CRC-32 implementation is also new.
* **Tests.** `tests/strand_test.c`, `tests/integration_test.py` (real-kernel
  FUSE tests and the randomized crash campaign), `tests/check.h` and
  `bench/recovery_diag.c` are new. `tests/fs_test.c` grew from the coursework
  test into the failure-matrix and malformed-image suite described in
  [docs/reliability.md](docs/reliability.md).
* **Milestone 3 engineering.** The module split of the file system, the
  explicit on-disk format (`src/format.c`), sorted extent indexing, the DATA
  cache (`src/cache.c`), their tests (`tests/format_test.c`,
  `tests/extent_test.c`, `tests/cache_test.c`, `tests/image_test.py`,
  `tests/interop.sh`) and the benchmarks in `bench/` were written after the
  coursework. Benchmark results were measured on StratumFS itself; none of
  the coursework's measurements are reused.
* **Build and documentation.** The build system, the Docker environment and
  all documentation are new.

## Development tools

AI coding tools were used both during the original coursework (which the
course permitted) and during the later engineering extensions, including
Milestone 3: the storage backend, the file system's later structure, tests,
benchmarks, build system and documentation.

Before Milestone 3, every change was reviewed by the author before it was
committed. Milestone 3 used a different workflow: the author authorized an
AI coding assistant in advance to create a series of local commits, each
after its own automated validation, without a review of each change before
it was committed. The complete Milestone 3 history then undergoes technical
review and the author's own review before it is published.

## Validation against course tests

During development, the course-provided FUSE and randomized crash harnesses
were run privately against StratumFS as an additional regression check. They
are not part of this repository, and its results do not depend on them.

## Publication and licensing

Permission to publish this coursework-derived implementation has been
obtained from the relevant academic authority. That permission covers
publishing the source in this repository. It is not a software license, and
it does not extend to the course-provided materials, which remain excluded.

No software license has been granted. All rights are reserved: no permission
to copy, modify or redistribute the code is granted to third parties.
