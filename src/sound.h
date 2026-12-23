/* SPDX-License-Identifier: MIT */
/*
 * The game's sound, taken from its own stream in PulseAudio. The output's
 * monitor would be simpler, but it is silent when the player has turned the
 * sound off, and has Leaf's own sounds in it.
 */
#ifndef LR_SOUND_H
#define LR_SOUND_H

#include <sys/types.h>

#include "timeline.h"

struct sound;

/* game: only streams of this process and its children. 0: every stream that
 * isn't Leaf's. Without PulseAudio the recording is silent, and it keeps trying. */
struct sound *sound_start(struct timeline *tl, pid_t game);

void sound_stop(struct sound *s);

/* True when process pid is parent or comes from it */
bool process_from(pid_t pid, pid_t parent);

#endif
