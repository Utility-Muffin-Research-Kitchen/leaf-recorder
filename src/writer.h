/* SPDX-License-Identifier: MIT */
/*
 * Writes a recording: H.264 as the encoder made it and the sound as FLAC, into
 * Matroska, which plays up to its last whole second however it ended.
 *
 * It has a thread of its own, because a card can keep a write waiting for a
 * second or more. The encoder's pictures queue up meanwhile. It stays a little
 * behind the clock, so that the sound of a moment is there when its picture is
 * written, and both go into the file in order.
 */
#ifndef LR_WRITER_H
#define LR_WRITER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "clock.h"
#include "timeline.h"

enum writer_state {
	WRITER_OK,
	WRITER_FULL,	/* stop now: the card has just enough room left */
	WRITER_FAILED,	/* a write failed, or there is no memory */
};

struct writer_config {
	const char *path;	/* the first file; later ones are NAME-2.mkv and so on */
	int width, height;
	double fps;		/* the screen's, for the file's header */
	int64_t file_limit;	/* start a new file after this many bytes; 0: FILE_LIMIT */
	int64_t reserve;	/* room to leave on the card; 0: RESERVE */
	struct rec_clock *clock;
	struct timeline *sound;
};

/* FAT32 ends at 4 GiB a file. The new one waits for a key frame, a few frames. */
#define FILE_LIMIT 4000000000LL

/* What the card keeps for save states and the like. On top of it the recorder
 * leaves as much as the recording itself takes, for the MP4 made of it later. */
#define RESERVE (64 * 1000 * 1000LL)

/* How far the writer stays behind: a piece of sound has its place TRACK_EARLY_NS
 * before it arrives and gets there TRACK_WAIT_NS after, and a bit */
#define WRITER_LAG_NS (700 * NS_PER_MS)

struct writer;

/* Says why on stderr and returns NULL when the file can't be made */
struct writer *writer_new(const struct writer_config *cfg);

/* True when the card has less room than a recording needs to start */
bool writer_no_room(const char *path, int64_t reserve);

/* One encoded picture (Annex B, taken apart in place), shown at sample at of the
 * recording. The first has to be a key frame with its parameter sets. */
bool writer_put(struct writer *w, uint8_t *data, size_t len, bool key, int64_t at);

/* The card is several seconds behind: leave pictures out until it isn't */
bool writer_behind(struct writer *w);

/* True once after the writer wants a key frame, to start a new file with */
bool writer_wants_key(struct writer *w);

enum writer_state writer_state(struct writer *w);

/* Writes what is due at now. The thread does nothing but call this, and tests
 * call it with a clock of their own. */
void writer_step(struct writer *w, int64_t now);

bool writer_start(struct writer *w);

struct writer_result {
	int files;
	int64_t bytes, pictures, samples;
};

/* The clock has stopped and every picture is in: waits for the rest of the sound,
 * finishes the file and frees the writer. False when that failed. */
bool writer_finish(struct writer *w, struct writer_result *result);

#endif
