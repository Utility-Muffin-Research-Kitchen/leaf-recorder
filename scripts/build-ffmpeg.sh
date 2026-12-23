#!/bin/bash
# build-ffmpeg.sh xylem|test: FFmpeg's libraries, static, with only what the recorder uses.
# xylem: cross-built for the boards. test: for the machine the tests run on, with the two
# decoders the tests check a finished clip with. Runs in the toolchain image (see the Makefile).
# LGPL 2.1 or later: no --enable-gpl, no --enable-nonfree, nothing from outside FFmpeg.
set -euo pipefail
cd "$(dirname "$0")/.."
. ./versions.env
kind=$1
out=$PWD/build/ffmpeg-$kind
stamp="$FFMPEG_SHA256 $TOOLCHAIN_IMAGE $(sha256sum < scripts/build-ffmpeg.sh)"
[ "$(cat "$out/stamp" 2>/dev/null)" = "$stamp" ] && exit 0

mkdir -p build/src
tar=build/src/ffmpeg-$FFMPEG_VERSION.tar.xz
[ -f "$tar" ] || { curl -fsSL "$FFMPEG_URL" -o "$tar.part" && mv "$tar.part" "$tar"; }
echo "$FFMPEG_SHA256  $tar" | sha256sum -c - >/dev/null || { echo "$tar: wrong checksum" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tar -xJf "$tar" -C "$work" --strip-components=1

decoders=flac
case $kind in
xylem)
	cross=(--enable-cross-compile --arch=aarch64 --cpu=cortex-a55 --target-os=linux
		--cross-prefix="$CROSS_COMPILE" --sysroot="$SYSROOT")
	;;
test)
	cross=(--cc=/usr/bin/gcc --ar=/usr/bin/ar --ranlib=/usr/bin/ranlib --nm=/usr/bin/nm --disable-asm)
	decoders=flac,h264,aac
	;;
*) echo "usage: build-ffmpeg.sh xylem|test" >&2; exit 2 ;;
esac
unset AS LD CC CPP CXX AR NM RANLIB STRIP OBJCOPY READELF CFLAGS CXXFLAGS LDFLAGS CPPFLAGS
cd "$work"
./configure "${cross[@]}" --prefix="$out" --pkg-config=false \
	--disable-autodetect --disable-everything --disable-programs --disable-doc --disable-debug \
	--disable-network --disable-avdevice --disable-avfilter --disable-swscale \
	--enable-encoder=flac,aac --enable-decoder=$decoders \
	--enable-muxer=matroska,mp4 --enable-demuxer=matroska,mov \
	--enable-protocol=file --enable-bsf=h264_metadata >/dev/null
grep -q '^#define FFMPEG_LICENSE "LGPL version 2.1 or later"' config.h || { echo "not an LGPL build" >&2; exit 1; }
make -j"$(nproc)" >/dev/null 2>"$work/err" || { tail -30 "$work/err" >&2; exit 1; }
rm -rf "$out"
make install >/dev/null
grep '^#define FFMPEG_CONFIGURATION' config.h > "$out/configuration.txt"
echo "$stamp" > "$out/stamp"
