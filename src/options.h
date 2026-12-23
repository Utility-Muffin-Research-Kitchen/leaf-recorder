/* SPDX-License-Identifier: MIT */
#ifndef LR_OPTIONS_H
#define LR_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

#define BITRATE_LEAST 500000
#define BITRATE_MOST 40000000
#define BITRATE_USUAL 5000000

struct options {
	enum { DO_RECORD, DO_FINISH, DO_HELP, DO_VERSION } what;
	const char *path;
	int bitrate;
	int group;		/* pictures from one key frame to the next */
	int finest;
	int game;		/* process; 0: any */
	int64_t file_limit, reserve;	/* 0: the usual */
	bool split, delete_source;
	int64_t part_limit;
};

/* False: it said what is wrong */
bool options_read(struct options *o, int argc, char **argv);

/* "4M", "2.5M", "800k", "4000000"; -1: not a number like that */
int64_t options_number(const char *s);

#endif
