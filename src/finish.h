/* SPDX-License-Identifier: MIT */
/*
 * Makes the MP4 of a finished recording. The picture is copied and the sound
 * becomes AAC. A recording that was cut off (no power, a crash) works as well.
 */
#ifndef LR_FINISH_H
#define LR_FINISH_H

#include <stdbool.h>
#include <stdint.h>

/* What Discord takes without paying: 10 MB, and it counts in thousands */
#define PART_LIMIT 10000000LL

enum finish_result {
	FINISH_OK,
	FINISH_FAILED,
	FINISH_BUSY,	/* it is still being recorded */
};

/* limit: the most bytes for one file; 0: one file of any size. Prints a line for
 * each file it made, or found made already. */
enum finish_result finish(const char *path, int64_t limit, bool delete_source);

#endif
