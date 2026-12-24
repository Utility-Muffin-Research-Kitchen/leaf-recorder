# leaf-recorder

Records games on a handheld that runs [Leaf](https://leaf.game) on xylem: the
Miniloong Pocket 1 (`mlp1`) and the Anbernic RG DS Plus (`rgdsplus`). You get
the whole picture the way you see it, upright and at 60 pictures a second, with
the sound the game makes.

The handheld's own video encoder does the heavy work, so a game keeps its speed
while you record it. There is no software encoder to fall back on: on a system
without the hardware encoder's driver, the program says so and stops.

## Record a game

```sh
leaf-recorder --pid 1234 /mnt/sdcard/Recordings/clip.mkv
```

It records until you stop it, and it finishes the file by itself.

| Option | What it does |
| --- | --- |
| `--bitrate RATE` | Bits a second for the picture, such as `4M` or `2.5M`. From `500k` to `40M`; `3M` if you leave it out. |
| `--pid PROCESS` | Records the sound of this process and everything it started. Without it, you get all sound except Leaf's own. |

| Signal | What it does |
| --- | --- |
| `SIGTERM`, `SIGINT`, `SIGHUP` | Finishes the file and ends. |
| `SIGUSR1` | Pauses. Nothing of the pause ends up in the recording. |
| `SIGUSR2` | Goes on after a pause. |

Muting the handheld or turning its volume down doesn't change the recording.
When the handheld goes to sleep, the recording leaves that time out, like a
pause.
With a TV connected and in use, the recording follows the picture to the TV and
back.

The recording is a Matroska file with H.264 video and lossless FLAC sound. It's
written out every second or two, so a crash or an empty battery costs you the
last moments and not the file. Near the 4 GB that a FAT32 card allows, the
recording goes on in a second file, `clip-2.mkv`. When the card is nearly full,
it finishes cleanly and leaves room for the MP4.

An existing file is never overwritten.

## Make an MP4

```sh
leaf-recorder --finish --split --delete-source /mnt/sdcard/Recordings/clip.mkv
```

`clip.mp4` appears next to the recording. The picture is copied as it is and
the sound becomes AAC, so this takes a few seconds for each minute.

| Option | What it does |
| --- | --- |
| `--split` | Makes parts under 10 MB: `clip-part1.mp4`, `clip-part2.mp4` and so on. One that fits in a single part is still called `clip.mp4`. At `3M`, a part holds about 25 seconds. |
| `--delete-source` | Removes the recording when the MP4 is complete. |

A recording that broke off because of a crash works too. One that's still being
made is refused. When the card can't be read, there is no MP4 and the recording
stays where it is.

## Using it from another program

Every line on standard output is meant for a program to read:

| Line | When |
| --- | --- |
| `recording PATH` | The first picture is in. Show your message now. |
| `file PATH` | The recording goes on in this file. |
| `paused`, `resumed` | A signal was carried out. |
| `finished stopped` | You stopped it, and the file is complete. |
| `finished card-full` | The card is nearly full, and the file is complete. |
| `finished no-encoder` | This system has no video encoder. |
| `finished failed` | Something broke. What was recorded up to then is in the file. |
| `made PATH` | One for each MP4 that `--finish` made. |

Messages for a log go to standard error.

| Exit code | Meaning |
| --- | --- |
| 0 | It worked, a full card included. |
| 1 | It failed. |
| 2 | The options are wrong. |
| 3 | There is no video encoder. |
| 4 | There is no room to start. |
| 5 | The recording is still being made (`--finish`). |

## Build it

You need Docker and `make`. Everything else is in xylem's toolchain image,
which is pinned in `versions.env` together with FFmpeg's version.

```sh
make            # build/mlp1/leaf-recorder and build/rgdsplus/leaf-recorder
make test       # the tests, on your computer
make package    # dist/leaf-recorder-<version>-<board>.zip
```

## How it works

- `src/screen.c` takes the buffer that is on the screen (`drmModeGetFB2`) at
  each refresh, and the GPU turns it upright and converts it to NV12 in memory
  that the encoder reads from. No pixel passes through the CPU.
- `src/encoder.c` talks to the encoder's V4L2 device itself. FFmpeg's
  `h264_v4l2m2m` doesn't hand over the H.264 headers in time for a Matroska
  file and hangs there.
- `src/sound.c` listens to the game's own PulseAudio streams. The monitor of the
  output would go silent with the volume. It also keeps asking PulseAudio how
  much of the game's sound still waits to be played, because the picture that
  belongs to it is on the screen already. The recording puts that sound back
  where it belongs. What an emulator holds back in buffers of its own doesn't
  show there, so the file has a small table with a measured time for each
  emulator in Leaf.
- `src/timeline.c` puts sound on the same clock as the pictures and stretches it
  by the tiny amount that the two hardware clocks differ. `src/clock.c` leaves
  the pauses out.
- `src/writer.c` writes the Matroska file in a thread of its own, so a slow card
  doesn't hold up the pictures.
- `src/finish.c` makes the MP4s.

## Licences

leaf-recorder is under the MIT licence, see `LICENSE`. The program contains
parts of FFmpeg, unchanged and under the LGPL 2.1 or later; `licenses/` says
which, and how to build the program with another version of FFmpeg.
