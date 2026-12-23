/* SPDX-License-Identifier: MIT */
/*
 * The recording's own time. It starts at 0 with the first picture and leaves
 * the pauses out. Picture and sound are both stamped with CLOCK_MONOTONIC and
 * turned into it here, so they can't drift apart.
 *
 * Counted in sound samples, so that a stretch between two pauses is a whole
 * number of them and the sound of a file is exactly as long as its picture.
 */
#ifndef LR_CLOCK_H
#define LR_CLOCK_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "util.h"

struct stretch {
	int64_t from, to;	/* CLOCK_MONOTONIC in samples; to: INT64_MAX while it runs */
	int64_t base;		/* the recording's sample at from */
};

/* The sound comes half a second behind, so the last few stretches are enough */
#define STRETCHES 16

struct rec_clock {
	pthread_mutex_t lock;
	struct stretch s[STRETCHES];
	int64_t count;		/* stretches so far; the newest is s[(count - 1) % STRETCHES] */
	int64_t awake;		/* see clock_awake(); 0: nobody says */
};

static inline int64_t ns_to_samples(int64_t ns)
{
	return ns / NS_PER_SEC * SOUND_RATE + ns % NS_PER_SEC * SOUND_RATE / NS_PER_SEC;
}

void clock_init(struct rec_clock *c);

/* The recording runs from the picture shown at this time on */
void clock_go(struct rec_clock *c, int64_t ns);

/* It stands still from this time on: the end of the last picture's own turn */
void clock_stop(struct rec_clock *c, int64_t ns);

/* The pictures have come this far. While it runs, clock_before() stops here: the
 * device may sleep, and then CLOCK_MONOTONIC can go on without it. Whoever wakes
 * up first must not take that time for a part of the recording. */
void clock_awake(struct rec_clock *c, int64_t ns);

/* CLOCK_MONOTONIC samples to the recording's: -1 when it stood still then */
int64_t clock_at(struct rec_clock *c, int64_t mono);

/* How much of the recording lies before a CLOCK_MONOTONIC sample */
int64_t clock_before(struct rec_clock *c, int64_t mono);

/* The running or first later stretch at a CLOCK_MONOTONIC sample; false: none yet */
bool clock_stretch(struct rec_clock *c, int64_t mono, struct stretch *out);

/* The recording's length so far, in samples; while it runs, up to its last stretch */
int64_t clock_length(struct rec_clock *c);

#endif
