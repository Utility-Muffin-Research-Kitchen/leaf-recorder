#!/bin/bash
# package.sh BOARD...: dist/leaf-recorder-<version>-<board>.zip and its .sha256.
# The same source gives the same zip: fixed dates, fixed order, no owner.
set -euo pipefail
cd "$(dirname "$0")/.."
. ./versions.env
mkdir -p dist
for board; do
	name=leaf-recorder-$VERSION-$board
	bin=build/$board/leaf-recorder
	# Nothing but what xylem has
	libs=$("${CROSS_COMPILE}readelf" -d "$bin" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
	[ -n "$libs" ] || { echo "$bin: can't tell what it needs" >&2; exit 1; }
	for lib in $libs; do
		case $lib in
		libc.so.6|libm.so.6|ld-linux-aarch64.so.1|libdrm.so.2|libgbm.so.1|libEGL.so.1|libGLESv2.so.2|libpulse.so.0) ;;
		*) echo "$bin needs $lib, which xylem may not have" >&2; exit 1 ;;
		esac
	done
	python3 -I - "$name" "dist/$name.zip" \
		"leaf-recorder=$bin" README.md=README.md LICENSE=LICENSE \
		licenses/README.md=licenses/README.md \
		licenses/FFmpeg-LGPL-2.1.txt=licenses/FFmpeg-LGPL-2.1.txt \
		licenses/FFmpeg-configuration.txt=build/ffmpeg-xylem/configuration.txt \
		licenses/versions.env=versions.env <<'PY'
import os, sys, zipfile
name, out, *files = sys.argv[1:]
with zipfile.ZipFile(out + ".part", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for f in files:
        to, path = f.split("=", 1)
        info = zipfile.ZipInfo(name + "/" + to, (2026, 1, 1, 0, 0, 0))
        info.create_system = 3
        info.compress_type = zipfile.ZIP_DEFLATED
        info.external_attr = (0o100755 if to == "leaf-recorder" else 0o100644) << 16
        z.writestr(info, open(path, "rb").read())
os.replace(out + ".part", out)
PY
	(cd dist && sha256sum "$name.zip" > "$name.zip.sha256")
	echo "  dist/$name.zip"
done
