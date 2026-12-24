/* SPDX-License-Identifier: MIT */
/*
 * The sound of a recording on the picture's clock.
 *
 * Every sound stream of the game is a track. A track gets the stream's pieces
 * as they arrive, each with the time it did, and works out when each sample was
 * really played. By then the picture that belongs to it has long been on the
 * screen, so it is laid down that much earlier. The sound card's clock isn't the
 * system's, and how far the sound is behind changes as a game goes on, so a track
 * is stretched by a hair, and never drifts.
 * Several tracks are mixed; where there is none, there is silence.
 */
#ifndef LR_TIMELINE_H
#define LR_TIMELINE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "clock.h"

/* How long a piece waits for the ones after it, which say how late it was */
#define TRACK_WAIT_NS (200 * NS_PER_MS)

/* The most a piece is laid down before it was played */
#define TRACK_EARLY_NS (400 * NS_PER_MS)

struct timeline;
struct track;

/* NULL without memory */
struct timeline *timeline_new(struct rec_clock *clock);
void timeline_free(struct timeline *tl);

struct track *track_new(struct timeline *tl);

/* frames of 16-bit stereo at SOUND_RATE that arrived at time t; NULL: silence */
void track_push(struct track *t, int64_t at, const int16_t *data, int frames);

/* At time at, the sound being played was ns behind the picture on the screen. To
 * be said often: the track goes by the average of the last two seconds. */
void track_behind(struct track *t, int64_t at, int64_t ns);

/* No more pieces. What it has is still laid down; the timeline frees it. */
void track_end(struct track *t);

/* Lays down the pieces that have waited long enough */
void timeline_run(struct timeline *tl, int64_t now);

/* The recording's next sound, up to its sample until, at most max frames.
 * Returns how many; 0 when it is there. Pauses are left out, each cut faded. */
int timeline_take(struct timeline *tl, int64_t until, int16_t *out, int max);

/* Samples given out so far */
int64_t timeline_taken(const struct timeline *tl);

#endif
