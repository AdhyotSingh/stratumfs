# Development and test environment for StratumFS.
# debian:bookworm-slim is multi-arch, so this builds natively on arm64 and
# amd64 hosts. The source tree is bind-mounted at /src by the Makefile's
# docker-* targets rather than copied into the image.
#
# Mounting a FUSE file system inside the container requires:
#   --device /dev/fuse --cap-add SYS_ADMIN --security-opt apparmor=unconfined
# (see `make docker-shell`).
FROM debian:bookworm-slim

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        gcc libc6-dev make pkg-config libfuse3-dev fuse3 python3 \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
CMD ["make", "BUILD=/tmp/build", "all", "test"]
