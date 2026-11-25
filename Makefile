# StratumFS build. The file system needs Linux with libfuse3; on other hosts
# use the docker-* targets, which run the same targets in a Linux container.

CC      ?= cc
CFLAGS  ?= -O2 -g
WARN    := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 \
           -Wstrict-prototypes -Wvla -Wundef
ifeq ($(WERROR),1)
WARN    += -Werror
endif
CPPFLAGS += -D_FILE_OFFSET_BITS=64 -Idevice
BUILD   ?= build

FUSE_CFLAGS = $(shell pkg-config fuse3 --cflags)
FUSE_LIBS   = $(shell pkg-config fuse3 --libs)

DEVICE  := device/strand.c device/strand.h
FS      := src/stratumfs.c $(DEVICE)

.PHONY: all test clean docker-image docker-build docker-test docker-shell

all: $(BUILD)/stratumfs

$(BUILD):
	mkdir -p $@

$(BUILD)/stratumfs: $(FS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(FUSE_CFLAGS) -o $@ src/stratumfs.c device/strand.c $(FUSE_LIBS)

$(BUILD)/fs_test: tests/fs_test.c $(FS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(FUSE_CFLAGS) -o $@ tests/fs_test.c device/strand.c $(FUSE_LIBS)

# The device has no FUSE dependency and builds on any POSIX host.
$(BUILD)/strand_test: tests/strand_test.c $(DEVICE) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -o $@ tests/strand_test.c device/strand.c

test: $(BUILD)/strand_test $(BUILD)/fs_test
	$(BUILD)/strand_test
	$(BUILD)/fs_test

clean:
	rm -rf $(BUILD)

# ---- Docker (native architecture of the host: arm64 or amd64) ----
IMAGE       ?= stratumfs-dev
DOCKER_RUN  := docker run --rm -v "$(CURDIR)":/src -w /src
# Mounting FUSE inside a container needs the device node and SYS_ADMIN.
DOCKER_FUSE := --device /dev/fuse --cap-add SYS_ADMIN --security-opt apparmor=unconfined

docker-image:
	docker build -t $(IMAGE) .

# Build artifacts stay inside the container (/tmp/build), not in the host tree.
docker-build: docker-image
	$(DOCKER_RUN) $(IMAGE) make BUILD=/tmp/build WERROR=1 all

docker-test: docker-image
	$(DOCKER_RUN) $(IMAGE) make BUILD=/tmp/build WERROR=1 all test

docker-shell: docker-image
	$(DOCKER_RUN) -it $(DOCKER_FUSE) $(IMAGE) bash
