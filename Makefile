# StratumFS build and regression workflow. The file system needs Linux with
# libfuse3; on other hosts use the docker-* targets. See docs/reliability.md
# for what each target verifies.

CC      ?= cc
CFLAGS  ?= -O2 -g
SANFLAGS ?=
WARN    := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 \
           -Wstrict-prototypes -Wvla -Wundef
ifeq ($(WERROR),1)
WARN    += -Werror
endif
CPPFLAGS += -D_FILE_OFFSET_BITS=64 -Isrc -Idevice -Itests
BUILD   ?= build
ALLFLAGS = $(CPPFLAGS) $(CFLAGS) $(SANFLAGS) $(WARN)

FUSE_CFLAGS = $(shell pkg-config fuse3 --cflags)
FUSE_LIBS   = $(shell pkg-config fuse3 --libs)

DEVICE  := device/strand.c device/strand.h
# File system modules (docs/architecture.md); main.c is the daemon only.
FS_SRCS := src/format.c src/cache.c src/store.c src/extent.c src/namespace.c src/snapshot.c src/transaction.c src/fuse_ops.c
FS      := $(FS_SRCS) $(wildcard src/*.h) $(DEVICE)
# Unit tests are killed rather than allowed to hang.
TIMEOUT := $(shell command -v timeout >/dev/null 2>&1 && echo "timeout --signal=KILL 900")
PYTHON  ?= python3

# Sanitizer runtime options: any finding fails the run (nonzero exit);
# leak detection is on. Crash-injection tests kill children with SIGKILL,
# which the tests distinguish from sanitizer exits (status 1 / SIGABRT).
export ASAN_OPTIONS  ?= detect_leaks=1:halt_on_error=1:abort_on_error=0:exitcode=86
export UBSAN_OPTIONS ?= print_stacktrace=1:halt_on_error=1:exitcode=87

.PHONY: help all test clean release test-release asan test-asan ubsan test-ubsan \
        integration integration-asan integration-ubsan crash-campaign integration-cache integration-cache-asan crash-campaign-cache diag-recovery bench bench-extent charts docker-charts check check-fuse \
        docker-image docker-build docker-test docker-check docker-shell docker-interop FORCE

all: $(BUILD)/stratumfs

help:
	@echo 'Build:        all (build/stratumfs), release, asan, ubsan, clean'
	@echo 'Unit tests:   test, test-release (-DNDEBUG), test-asan, test-ubsan, check (all four, -Werror)'
	@echo 'FUSE (Linux): integration, integration-asan, integration-ubsan,'
	@echo '              crash-campaign SEEDS="1 2 3" ROUNDS=100, integration-cache[-asan],'
	@echo '              crash-campaign-cache (with --cache-mib 16), check-fuse (all of these)'
	@echo 'Diagnostics:  diag-recovery (recovery-cost measurements; not a benchmark)'
	@echo 'Benchmarks:   bench [BENCH_ARGS="-q"] (in-process); bench/compare.sh m2=05708c3 new=WORKTREE'
	@echo 'Charts:       charts (needs matplotlib) or docker-charts'
	@echo 'Docker:       docker-test, docker-check [PLATFORM=linux/amd64], docker-shell,'
	@echo '              docker-interop (arm64/amd64 and baseline image interoperability)'
	@echo 'See docs/reliability.md#regression-workflow.'

$(BUILD):
	mkdir -p $@

# Rebuild everything in $(BUILD) whenever the compiler or flags change, so a
# build directory never mixes configurations.
$(BUILD)/.flags: FORCE | $(BUILD)
	@echo '$(CC) $(ALLFLAGS)' | cmp -s - $@ || echo '$(CC) $(ALLFLAGS)' > $@

$(BUILD)/stratumfs: src/main.c $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ src/main.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

$(BUILD)/fs_test: tests/fs_test.c tests/check.h $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ tests/fs_test.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

# The device has no FUSE dependency and builds on any POSIX host.
$(BUILD)/strand_test: tests/strand_test.c tests/check.h $(DEVICE) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) -o $@ tests/strand_test.c device/strand.c

$(BUILD)/recovery_diag: bench/recovery_diag.c $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ bench/recovery_diag.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

$(BUILD)/format_test: tests/format_test.c tests/check.h $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ tests/format_test.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

# Prints the committed snapshot's digest (tests/interop.sh).
$(BUILD)/snapshot_tool: tests/snapshot_tool.c $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ tests/snapshot_tool.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

$(BUILD)/extent_test: tests/extent_test.c tests/check.h $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ tests/extent_test.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

$(BUILD)/extent_bench: bench/extent_bench.c src/extent.c src/extent.h $(BUILD)/.flags
	$(CC) $(ALLFLAGS) -o $@ bench/extent_bench.c src/extent.c

$(BUILD)/cache_test: tests/cache_test.c tests/check.h $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -o $@ tests/cache_test.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)

# fs_test runs twice: as the strict uncached baseline, and with a 16 MiB DATA
# cache on every mount (the same assertions must hold).
test: $(BUILD)/strand_test $(BUILD)/fs_test $(BUILD)/format_test $(BUILD)/extent_test $(BUILD)/cache_test
	$(TIMEOUT) $(BUILD)/strand_test
	$(TIMEOUT) $(BUILD)/fs_test
	STRATUMFS_TEST_CACHE_MIB=16 $(TIMEOUT) $(BUILD)/fs_test
	$(TIMEOUT) $(BUILD)/format_test
	$(TIMEOUT) $(BUILD)/extent_test
	$(TIMEOUT) $(BUILD)/cache_test

clean:
	rm -rf build

# ---- configurations (each in its own build directory) ----
RELEASE_FLAGS = BUILD=build/release CFLAGS="-O2 -g -DNDEBUG"
ASAN_FLAGS    = BUILD=build/asan CFLAGS="-O1 -g -fno-omit-frame-pointer" \
                SANFLAGS="-fsanitize=address"
UBSAN_FLAGS   = BUILD=build/ubsan CFLAGS="-O1 -g -fno-omit-frame-pointer" \
                SANFLAGS="-fsanitize=undefined -fno-sanitize-recover=all"

release:
	$(MAKE) $(RELEASE_FLAGS) all
test-release:
	$(MAKE) $(RELEASE_FLAGS) all test
asan:
	$(MAKE) $(ASAN_FLAGS) all build/asan/strand_test build/asan/fs_test build/asan/format_test build/asan/extent_test build/asan/cache_test
test-asan:
	$(MAKE) $(ASAN_FLAGS) all test
ubsan:
	$(MAKE) $(UBSAN_FLAGS) all build/ubsan/strand_test build/ubsan/fs_test build/ubsan/format_test build/ubsan/extent_test build/ubsan/cache_test
test-ubsan:
	$(MAKE) $(UBSAN_FLAGS) all test

# ---- real-kernel FUSE (needs /dev/fuse and fusermount3) ----
integration: all
	$(PYTHON) tests/integration_test.py --binary $(BUILD)/stratumfs
integration-asan:
	$(MAKE) $(ASAN_FLAGS) all
	$(PYTHON) tests/integration_test.py --binary build/asan/stratumfs --sanitized
integration-ubsan:
	$(MAKE) $(UBSAN_FLAGS) all
	$(PYTHON) tests/integration_test.py --binary build/ubsan/stratumfs --sanitized
SEEDS  ?= 1 2 3
ROUNDS ?= 100
crash-campaign: all
	$(PYTHON) tests/integration_test.py --binary $(BUILD)/stratumfs --campaign \
	    --seeds $(SEEDS) --rounds $(ROUNDS)
# The same suites with a 16 MiB DATA cache on every daemon.
CACHE_ARGS ?= --cache-mib 16
integration-cache: all
	$(PYTHON) tests/integration_test.py --binary $(BUILD)/stratumfs --daemon-args="$(CACHE_ARGS)"
integration-cache-asan:
	$(MAKE) $(ASAN_FLAGS) all
	$(PYTHON) tests/integration_test.py --binary build/asan/stratumfs --sanitized --daemon-args="$(CACHE_ARGS)"
crash-campaign-cache: all
	$(PYTHON) tests/integration_test.py --binary $(BUILD)/stratumfs --campaign \
	    --seeds $(SEEDS) --rounds $(ROUNDS) --daemon-args="$(CACHE_ARGS)"

diag-recovery: $(BUILD)/recovery_diag
	$(BUILD)/recovery_diag

# In-process comparative benchmark (bench/fsbench.c) of this tree; see
# docs/performance.md. bench/compare.sh runs it against other revisions.
$(BUILD)/fsbench: bench/fsbench.c bench/adapter.h bench/adapter_m3.c tests/check.h $(FS) $(BUILD)/.flags
	$(CC) $(ALLFLAGS) $(FUSE_CFLAGS) -Ibench -DBENCH_REV='"tree"' -DBENCH_CFLAGS='"$(CFLAGS)"' \
	    -o $@ bench/fsbench.c bench/adapter_m3.c $(FS_SRCS) device/strand.c $(FUSE_LIBS)
bench: $(BUILD)/fsbench
	$(BUILD)/fsbench $(BENCH_ARGS)
bench-extent: $(BUILD)/extent_bench
	$(BUILD)/extent_bench $(BENCH_OUT)
# Charts in docs/assets/ from bench/results/ (needs matplotlib; see
# bench/requirements-plot.txt). docker-charts runs it in a pinned container.
charts:
	$(PYTHON) bench/plot_results.py
docker-charts:
	docker run --rm -v "$(CURDIR)":/src -w /src python:3.12-slim sh -c \
	    'pip install -q --root-user-action=ignore -r bench/requirements-plot.txt && python3 bench/plot_results.py'

# Everything that does not need FUSE, then everything that does.
check:
	$(MAKE) WERROR=1 all test
	$(MAKE) WERROR=1 test-release
	$(MAKE) WERROR=1 test-asan
	$(MAKE) WERROR=1 test-ubsan
check-fuse:
	$(MAKE) WERROR=1 integration
	$(MAKE) WERROR=1 integration-asan
	$(MAKE) WERROR=1 integration-ubsan
	$(MAKE) WERROR=1 crash-campaign
	$(MAKE) WERROR=1 integration-cache
	$(MAKE) WERROR=1 integration-cache-asan
	$(MAKE) WERROR=1 crash-campaign-cache

# ---- Docker (native architecture of the host: arm64 or amd64) ----
IMAGE       ?= stratumfs-dev
PLATFORM    ?=
DOCKER_RUN  := docker run --rm $(if $(PLATFORM),--platform $(PLATFORM)) \
               -v "$(CURDIR)":/src:ro -w /tmp
# Mounting FUSE inside a container needs the device node and SYS_ADMIN.
DOCKER_FUSE := --device /dev/fuse --cap-add SYS_ADMIN --security-opt apparmor=unconfined
# The source is mounted read-only and copied, so builds for different
# architectures never share artifacts with each other or with the host.
IN_COPY     := sh -c 'cp -r /src /tmp/w && cd /tmp/w && rm -rf build && make "$$@"' make

docker-image:
	docker build $(if $(PLATFORM),--platform $(PLATFORM)) -t $(IMAGE)$(if $(PLATFORM),-$(subst /,-,$(PLATFORM))) .

DIMG = $(IMAGE)$(if $(PLATFORM),-$(subst /,-,$(PLATFORM)))
docker-build: docker-image
	$(DOCKER_RUN) $(DIMG) $(IN_COPY) WERROR=1 all
docker-test: docker-image
	$(DOCKER_RUN) $(DIMG) $(IN_COPY) WERROR=1 all test
docker-check: docker-image
	$(DOCKER_RUN) $(DOCKER_FUSE) $(DIMG) $(IN_COPY) check check-fuse
docker-shell: docker-image
	$(DOCKER_RUN) -it $(DOCKER_FUSE) $(DIMG) bash
# Cross-architecture and baseline (05708c3) image interoperability (both images).
docker-interop:
	$(MAKE) docker-image
	$(MAKE) docker-image PLATFORM=linux/amd64
	tests/interop.sh
