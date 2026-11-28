#!/bin/sh
# Cross-architecture and cross-version image interoperability (Docker).
#
#   tests/interop.sh [M2-COMMIT]        (default 05708c3, the Milestone 2 tree)
#
# 1. For arm64 -> amd64 and amd64 -> arm64: architecture A creates and
#    checks an image (tests/image_test.py), B checks it, extends it and
#    checks it, A checks the result. After each step tests/snapshot_tool
#    prints digests of the stored and the re-encoded snapshot stream; the
#    script requires both architectures to report identical digests for
#    the same image state.
# 2. The Milestone 2 encoder writes the golden format-1 vector on both
#    architectures (tests/m2_encoder_check.c).
# 3. A Milestone 2 binary creates an image on arm64; this tree checks and
#    extends it on amd64; the Milestone 2 binary checks the result.
#
# The working tree is copied read-only into each container; images live in
# build/interop. Needs the development images for both platforms
# (make docker-image; make docker-image PLATFORM=linux/amd64).
set -eu
cd "$(dirname "$0")/.."
M2=${1:-05708c3}
OUT=build/interop
rm -rf "$OUT" && mkdir -p "$OUT/m2"
# From the top level: run in a subdirectory, git archive exports only it.
git -C "$(git rev-parse --show-toplevel)" archive "$M2" | tar -xf - -C "$OUT/m2"
[ -f "$OUT/m2/Makefile" ] || { echo "FAIL: could not export $M2"; exit 1; }
FUSE="--device /dev/fuse --cap-add SYS_ADMIN --security-opt apparmor=unconfined"

# run PLATFORM COMMAND...: in a fresh container, with this tree built in
# /tmp/w and the Milestone 2 tree built in /tmp/m2.
run() {
    plat=$1; shift
    img=stratumfs-dev; [ "$plat" = linux/amd64 ] && img=stratumfs-dev-linux-amd64
    # shellcheck disable=SC2086
    docker run --rm --platform "$plat" $FUSE -v "$PWD":/src:ro -v "$PWD/$OUT":/out "$img" sh -c '
        set -eu
        cp -r /src /tmp/w && cd /tmp/w && rm -rf build && make -s WERROR=1 all build/snapshot_tool >/dev/null
        cp -r /out/m2 /tmp/m2
        cd /tmp/m2 && rm -rf build && make -s all >/dev/null && cd /tmp/w
        B=/tmp/w/build/stratumfs M2B=/tmp/m2/build/stratumfs T=/tmp/w/tests/image_test.py D=/tmp/w/build/snapshot_tool
        echo "[$(uname -m)] $1"; eval "$1"' sh "$*"
}
# step FILE PLATFORM COMMAND: run, keep the output in FILE, show it, and
# stop the whole script if the step fails (no pipeline may hide a status).
step() {
    f=$1; shift
    if run "$@" > "$f" 2>&1; then cat "$f"; else cat "$f"; echo "FAIL: step on $1 failed"; exit 1; fi
}
digest() { grep '^format' "$1" | sed 's/ canonical.*//'; }
# same_digest A B: both steps printed a digest, and they are equal.
same_digest() {
    da=$(digest "$1"); db=$(digest "$2")
    [ -n "$da" ] && [ -n "$db" ] && [ "$da" = "$db" ]
}

for dir in "linux/arm64 linux/amd64" "linux/amd64 linux/arm64"; do
    set -- $dir
    a=$1 b=$2 i=/out/$(echo "$a" | tr / _)-to-$(echo "$b" | tr / _).img
    step "$OUT/s1a" "$a" "python3 \$T --binary \$B --image $i create && python3 \$T --binary \$B --image $i check created && \$D $i"
    step "$OUT/s1b" "$b" "python3 \$T --binary \$B --image $i check created && \$D $i"
    same_digest "$OUT/s1a" "$OUT/s1b" || { echo "FAIL: snapshot digests missing or different ($a, $b)"; exit 1; }
    step "$OUT/s2b" "$b" "python3 \$T --binary \$B --image $i modify && python3 \$T --binary \$B --image $i check modified && \$D $i"
    step "$OUT/s2a" "$a" "python3 \$T --binary \$B --image $i check modified && \$D $i"
    same_digest "$OUT/s2a" "$OUT/s2b" || { echo "FAIL: snapshot digests missing or different ($b, $a)"; exit 1; }
    echo "ok   $a -> $b -> $a: identical state and snapshot digests"
done

for p in linux/arm64 linux/amd64; do
    step "$OUT/m2check" "$p" 'gcc -std=c11 -O2 -D_FILE_OFFSET_BITS=64 -I/tmp/m2/src -I/tmp/m2/device $(pkg-config fuse3 --cflags) -o /tmp/m2check /tmp/w/tests/m2_encoder_check.c /tmp/m2/device/strand.c $(pkg-config fuse3 --libs) && /tmp/m2check'
done

i=/out/m2-arm64-to-m3-amd64.img
step "$OUT/m2a" linux/arm64 "python3 \$T --binary \$M2B --image $i create && python3 \$T --binary \$M2B --image $i check created"
step "$OUT/m2b" linux/amd64 "python3 \$T --binary \$B --image $i check created && python3 \$T --binary \$B --image $i modify && python3 \$T --binary \$B --image $i check modified"
step "$OUT/m2c" linux/arm64 "python3 \$T --binary \$M2B --image $i check modified"
echo "ok   Milestone 2 (arm64) -> this tree (amd64) -> Milestone 2 (arm64)"
echo "PASS: interoperability"
