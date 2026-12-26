#!/bin/sh
# Builds realesrgan-ncnn-vulkan for Linux from one upstream commit, and checks a binary of it.
# The release uses it for the Linux ARM64 payload, where the pinned release zip has no binary:
# release.yml runs "build" there as an optional step, and the payload is built without the
# upscaler if that fails. The x86-64 payload keeps its pinned binary, which release.yml tests
# with "check".
#
#   sh tools/upscaler/build-linux.sh build OUT_DIR WORK_DIR
#       Fetches COMMIT with the submodules it records, builds it in WORK_DIR, checks the result,
#       and moves realesrgan-ncnn-vulkan into OUT_DIR. Nothing reaches OUT_DIR unless the check
#       passes. WORK_DIR is emptied first; OUT_DIR and WORK_DIR must differ.
#   sh tools/upscaler/build-linux.sh check BINARY MODELS_DIR SCRATCH_DIR
#       Checks BINARY: its libraries must resolve, the glibc it needs is printed, and it must turn
#       a 4x4 image into 16x16 with MODELS_DIR (tools/upscaler/models, as the payload has it).
#
# Needs git, cmake, a C++ compiler, the Vulkan headers and loader, binutils (ldd, objdump), and
# python3. The check needs a Vulkan device: mesa's lavapipe serves one on a machine without a GPU.
set -eu

UPSTREAM=https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan.git
# Tag v0.2.0, which is also master at this commit (2022-04-24).
COMMIT=37026f49824c5cf84062e7c6a5dd71445dcf610f
# The submodules that commit records (src/ncnn and src/libwebp), and the glslang that src/ncnn
# records. Any other commit stops the build.
NCNN=6125c9f47cd14b589de0521350668cf9d3d37e3c
LIBWEBP=8ea81561d2fdd382da60f57958741a7c23a18eb6
GLSLANG=4afd69177258d0636f78d2c4efb823ab6382a187

HERE=$(cd "$(dirname "$0")" && pwd)

die() {
    echo "build-linux: $*" >&2
    exit 1
}

usage() {
    echo "usage: sh tools/upscaler/build-linux.sh build OUT_DIR WORK_DIR" >&2
    echo "       sh tools/upscaler/build-linux.sh check BINARY MODELS_DIR SCRATCH_DIR" >&2
    exit 2
}

# The binary's libraries must all resolve here, and the glibc it needs is printed.
# Then a 4x4 image goes through it with the arguments the HD art generator uses
# (tools/hdtex/hdtex_upscale.py), and the output must be 16x16.
check() {
    binary=$1
    models=$2
    scratch=$3
    [ -f "$binary" ] || die "$binary is missing"
    [ -x "$binary" ] || die "$binary is not executable"
    [ -d "$models" ] || die "$models is missing"
    binary=$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")
    models=$(cd "$models" && pwd)
    mkdir -p "$scratch"
    scratch=$(cd "$scratch" && pwd)

    if ldd "$binary" | grep -q 'not found'; then
        ldd "$binary" >&2
        die "$binary needs libraries that are not installed"
    fi
    echo "build-linux: libraries of $binary:"
    ldd "$binary" || die "$binary is not a dynamic executable"
    echo "build-linux: glibc needed: $(objdump -T "$binary" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -n 1)"

    python3 -I - "$scratch/in.png" <<'PY' || die "could not write the 4x4 test image"
import struct
import sys
import zlib

def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

# Four rows of four RGB pixels, each row led by filter type 0.
rows = b"".join(b"\x00" + b"".join(bytes((x * 60, y * 60, 128)) for x in range(4)) for y in range(4))
png = (b"\x89PNG\r\n\x1a\n"
       + chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 4, 8, 2, 0, 0, 0))
       + chunk(b"IDAT", zlib.compress(rows))
       + chunk(b"IEND", b""))
with open(sys.argv[1], "wb") as image:
    image.write(png)
PY

    rm -f "$scratch/out.png"
    "$binary" -i "$scratch/in.png" -o "$scratch/out.png" -n realesrgan-x4plus -s 4 -f png -m "$models" \
        || die "$binary failed on the 4x4 image"

    python3 -I - "$scratch/out.png" <<'PY' || die "$binary did not make a 16x16 image"
import struct
import sys

with open(sys.argv[1], "rb") as image:
    head = image.read(24)
if head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
    sys.exit("the output is not a PNG")
width, height = struct.unpack(">II", head[16:24])
if (width, height) != (16, 16):
    sys.exit(f"the output is {width}x{height}, not 16x16")
PY
    echo "build-linux: $binary turned a 4x4 image into 16x16"
}

build() {
    out=$1
    work=$2
    [ "$out" != "$work" ] || die "OUT_DIR and WORK_DIR must differ"
    rm -rf "$work"
    mkdir -p "$work"
    work=$(cd "$work" && pwd)

    src="$work/src"
    git init -q "$src"
    git -C "$src" remote add origin "$UPSTREAM"
    git -C "$src" fetch -q --depth 1 origin "$COMMIT"
    git -C "$src" -c advice.detachedHead=false checkout -q FETCH_HEAD
    [ "$(git -C "$src" rev-parse HEAD)" = "$COMMIT" ] || die "the fetched commit is not $COMMIT"
    # Upstream records its submodules by SSH address, which a machine without a GitHub key cannot
    # read. git passes this rewrite on to the submodules' own clones.
    git -C "$src" -c url.https://github.com/.insteadOf=git@github.com: \
        submodule update -q --init --recursive --depth 1
    [ "$(git -C "$src/src/ncnn" rev-parse HEAD)" = "$NCNN" ] || die "src/ncnn is not $NCNN"
    [ "$(git -C "$src/src/libwebp" rev-parse HEAD)" = "$LIBWEBP" ] || die "src/libwebp is not $LIBWEBP"
    [ "$(git -C "$src/src/ncnn/glslang" rev-parse HEAD)" = "$GLSLANG" ] || die "src/ncnn/glslang is not $GLSLANG"

    # ncnn is linked in statically, so the binary needs no libncnn beside it.
    # CMake 4 refuses a cmake_minimum_required below 3.5; this policy floor lets the older
    # CMakeLists of the upstream tree and its submodules configure.
    cmake -S "$src/src" -B "$work/build" -DCMAKE_BUILD_TYPE=Release \
        -DNCNN_SHARED_LIB=OFF -DNCNN_BUILD_TOOLS=OFF -DNCNN_BUILD_EXAMPLES=OFF \
        -DNCNN_BUILD_TESTS=OFF -DNCNN_BUILD_BENCHMARK=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5
    cmake --build "$work/build" --parallel "$(nproc)"
    built=$(find "$work/build" -type f -name realesrgan-ncnn-vulkan | head -n 1)
    [ -n "$built" ] || die "the build made no realesrgan-ncnn-vulkan"

    stage="$work/bin"
    mkdir -p "$stage"
    cp "$built" "$stage/realesrgan-ncnn-vulkan"
    chmod 755 "$stage/realesrgan-ncnn-vulkan"
    # The models are the checkout's, the ones the payload ships with any binary.
    check "$stage/realesrgan-ncnn-vulkan" "$HERE/models" "$work/check"

    mkdir -p "$(dirname "$out")"
    rm -rf "$out"
    mv "$stage" "$out"
    echo "build-linux: $out holds the checked realesrgan-ncnn-vulkan"
}

case "${1:-}" in
build)
    [ $# -eq 3 ] || usage
    build "$2" "$3"
    ;;
check)
    [ $# -eq 4 ] || usage
    check "$2" "$3" "$4"
    ;;
*)
    usage
    ;;
esac
