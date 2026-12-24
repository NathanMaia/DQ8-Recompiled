#!/bin/sh
# Build a DQ8Recomp AppImage: AppDir -> squashfs, then runtime + squashfs.
# Usage: build-appimage.sh <launcher> <payload-dir> <recomplauncher.json> <x86_64|aarch64> <out>
set -eu

die() {
    echo "build-appimage: $*" >&2
    exit 1
}

if [ "$#" -ne 5 ]; then
    echo "usage: $0 <launcher> <payload-dir> <recomplauncher.json> <x86_64|aarch64> <out>" >&2
    exit 2
fi
LAUNCHER=$1
PAYLOAD_DIR=$2
RECOMP_JSON=$3
ARCH=$4
OUT=$5

HERE=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$HERE/../.." && pwd)
ICON="$REPO_ROOT/res/icon/dq8.png"

# Pins: RUNTIME_RELEASE, RUNTIME_REPO and RUNTIME_SHA256_<arch>.
. "$HERE/runtime.lock"
case "$ARCH" in
    x86_64) SHA256=${RUNTIME_SHA256_x86_64:-} ;;
    aarch64) SHA256=${RUNTIME_SHA256_aarch64:-} ;;
    *) die "unsupported architecture: $ARCH" ;;
esac
[ -n "$SHA256" ] || die "empty sha256 pin for $ARCH in runtime.lock"

[ -f "$LAUNCHER" ] || die "launcher not found: $LAUNCHER"
[ -d "$PAYLOAD_DIR" ] || die "payload directory not found: $PAYLOAD_DIR"
[ -f "$RECOMP_JSON" ] || die "recomplauncher.json not found: $RECOMP_JSON"
[ -f "$ICON" ] || die "icon not found: $ICON"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
APPDIR="$WORK/AppDir"
RUNTIME_NAME="runtime-$ARCH"

mkdir -p "$APPDIR/usr/bin/payload"
cp "$HERE/AppRun" "$APPDIR/AppRun"
chmod 755 "$APPDIR/AppRun"
cp "$RECOMP_JSON" "$APPDIR/recomplauncher.json"
cp "$HERE/dq8recomp.desktop" "$APPDIR/dq8recomp.desktop"
cp "$ICON" "$APPDIR/dq8recomp.png"
cp "$ICON" "$APPDIR/.DirIcon"
cp "$LAUNCHER" "$APPDIR/usr/bin/dq8-launcher"
chmod 755 "$APPDIR/usr/bin/dq8-launcher"
cp -a "$PAYLOAD_DIR/." "$APPDIR/usr/bin/payload/"

mksquashfs "$APPDIR" "$WORK/fs.squashfs" -root-owned -comp zstd -noappend

curl -fsSL -o "$WORK/$RUNTIME_NAME" \
    "$RUNTIME_REPO/releases/download/$RUNTIME_RELEASE/$RUNTIME_NAME"
printf '%s  %s\n' "$SHA256" "$RUNTIME_NAME" > "$WORK/runtime.sha256"
(cd "$WORK" && sha256sum -c runtime.sha256)

cat "$WORK/$RUNTIME_NAME" "$WORK/fs.squashfs" > "$OUT"
chmod +x "$OUT"

RUNTIME_SIZE=$(stat -c%s "$WORK/$RUNTIME_NAME")
LISTING=$(unsquashfs -o "$RUNTIME_SIZE" -l "$OUT")
for entry in 'recomplauncher\.json' 'AppRun' 'usr/bin/payload/payload\.json'; do
    printf '%s\n' "$LISTING" | grep -Eq "^squashfs-root/$entry\$" || die "output image is missing $entry"
done
echo "built $OUT"
