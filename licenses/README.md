# Software inside leaf-recorder

## FFmpeg

The program contains FFmpeg's libavformat, libavcodec, libswresample and
libavutil, unchanged, from the release that `versions.env` names:
<https://ffmpeg.org/releases/>. They are under the GNU Lesser General Public
License, version 2.1 or later, see `FFmpeg-LGPL-2.1.txt`. FFmpeg's GPL and
nonfree parts are switched off.

This program uses libraries from the FFmpeg project under the LGPLv2.1. FFmpeg
belongs to its developers: <https://ffmpeg.org>.

### Build it with another FFmpeg

The LGPL gives you the right to put your own version of FFmpeg in this program.
All of its source and its build scripts are in the leaf-recorder repository:

1. In `versions.env`, set `FFMPEG_VERSION`, `FFMPEG_URL` and `FFMPEG_SHA256` to
   the release you want. For your own changes, point `FFMPEG_URL` at your own
   `.tar.xz`, or change `scripts/build-ffmpeg.sh`, which has every option that
   FFmpeg is configured with.
2. Run `make mlp1` or `make rgdsplus`.

## Used from the system

The program uses these libraries of xylem and doesn't contain them: glibc,
libdrm, libgbm, EGL, OpenGL ES and PulseAudio's client library.
