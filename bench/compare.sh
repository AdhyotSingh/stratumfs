#!/bin/sh
# Run bench/fsbench.c against several StratumFS revisions with identical
# workloads, compiler and flags.
#
#   bench/compare.sh [-p PLATFORM] [-a "FSBENCH ARGS"] NAME=REV [NAME=REV ...]
#
# REV is a commit (exported with `git archive`, never checked out) or
# WORKTREE for the current working tree. The CURRENT bench/ harness and
# tests/check.h are copied over every exported tree, so only the file system
# differs between revisions. Each revision is built and run in a fresh
# container of the development image (make docker-image), one after another.
# Results: build/bench/results/NAME_<arch>.json and NAME_<arch>.txt.
#
# Example (baseline against the working tree):
#   bench/compare.sh m2=05708c3 final=WORKTREE
set -eu
cd "$(dirname "$0")/.."
PLATFORM=
ARGS="-r 5 -c 0,16,64"
while getopts p:a: opt; do
    case $opt in
    p) PLATFORM=$OPTARG ;;
    a) ARGS=$OPTARG ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -gt 0 ] || { echo "usage: $0 [-p PLATFORM] [-a ARGS] NAME=REV ..." >&2; exit 2; }
IMAGE=stratumfs-dev${PLATFORM:+-$(echo "$PLATFORM" | tr / -)}
OUT=build/bench
mkdir -p "$OUT/results"
for spec in "$@"; do
    name=${spec%%=*} rev=${spec#*=}
    tree=$OUT/trees/$name
    rm -rf "$tree" && mkdir -p "$tree"
    if [ "$rev" = WORKTREE ]; then
        git ls-files -co --exclude-standard | tar -cf - -T - | tar -xf - -C "$tree"
        desc="worktree@$(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src device || echo +dirty)"
    else
        git archive "$rev" | tar -xf - -C "$tree"
        desc=$(git rev-parse --short "$rev")
    fi
    mkdir -p "$tree/bench" "$tree/tests"
    cp bench/fsbench.c bench/adapter.h bench/adapter_m*.c "$tree/bench/"
    cp tests/check.h "$tree/tests/"
    echo "== $name ($desc)"
    docker run --rm ${PLATFORM:+--platform "$PLATFORM"} -v "$PWD/$OUT":/out -w /out/trees/$name "$IMAGE" sh -c '
        set -eu
        CFLAGS="-std=c11 -O2 -g -D_FILE_OFFSET_BITS=64"
        if [ -f src/stratumfs.c ]; then
            SRCS="bench/adapter_m2.c"; INC="-Isrc"
        else
            SRCS="bench/adapter_m3.c $(ls src/*.c | grep -v src/main.c)"; INC="-Isrc"
            [ -f src/cache.c ] && INC="$INC -DHAVE_CACHE"
        fi
        gcc $CFLAGS $INC -Idevice -Itests -Ibench $(pkg-config fuse3 --cflags) \
            -DBENCH_REV="\"$1\"" -DBENCH_CFLAGS="\"$CFLAGS\"" \
            -o /tmp/fsbench bench/fsbench.c $SRCS device/strand.c $(pkg-config fuse3 --libs)
        arch=$(uname -m)
        /tmp/fsbench -o "/out/results/$2_$arch.json" $3 | tee "/out/results/$2_$arch.txt"
    ' sh "$desc" "$name" "$ARGS"
done
