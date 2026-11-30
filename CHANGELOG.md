# Changelog

Development milestones of StratumFS. Each entry names the commits it spans;
the documents linked from the [README](README.md) describe the current state
in full.

## 1.0.0 (2026-11-30)

First versioned release. It marks the completion of the planned development
scope (Milestones 1–4, below and here); it does not certify production
readiness. Milestone 4, presentation and release preparation, changed neither
file system behavior nor the on-disk format.

- Charts generated from the committed raw results (`bench/plot_results.py`,
  `docs/assets/`), and a metadata-scaling benchmark (`fsbench -w scale`).
- Rewritten README; diagrams of the module structure, on-disk layout,
  transaction lifecycle, recovery and read path; corrected module call graph.
- GitHub Actions workflows for builds and tests on amd64 and arm64.
- Fixed: the superblock device test was nondeterministic (its corruption
  occasionally changed nothing). Only the test changed.

## Milestone 3: architecture, format and performance (5a7d3bd..172749f)

- The single source file split into nine modules with a single publication
  point (`publish()` in `src/transaction.c`).
- Explicit, versioned little-endian on-disk format (format version 1),
  byte-compatible with Milestone 2 images; other versions are refused
  without modifying the image. Fixed: times before 1970 made an image
  unmountable; they are now refused with `EINVAL`.
- Sorted extent arrays with binary-search lookup.
- Optional, bounded DATA cache scoped to one device instance (`--cache-mib`,
  off by default).
- Comparative benchmarks against Milestone 2, including the regressions.

## Milestone 2: reliability (42c1dd9..05708c3)

- Bounded write retries, byte-exact reconciliation of ambiguous appends,
  device poisoning and a read-only degraded mode.
- Publication separated from durability; application `fsync`/`fsyncdir`.
- Tail-corruption detection and the `--discard-corrupt-tail` override;
  defensive snapshot validation.
- Deterministic fault injection, sanitizer builds, real-kernel FUSE tests,
  randomized crash campaigns, recovery-cost diagnostics.

## Milestone 1: foundation (b615780..c4b6e57)

- The file system: copy-on-write DATA chunks, full metadata snapshots
  published by a COMMIT, history-independent recovery of the committed root.
- The independent Strand storage backend.
- Academic provenance and publication permission.
