/* SPDX-License-Identifier: MIT */
#include "options.h"

#include <getopt.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "finish.h"
#include "util.h"

enum { OPT_FINISH = 1, OPT_SPLIT, OPT_DELETE, OPT_PID, OPT_BITRATE, OPT_GROUP, OPT_FINEST,
       OPT_FILE_LIMIT, OPT_RESERVE, OPT_PART_LIMIT, OPT_HELP, OPT_VERSION };

static const struct option names[] = {
	{ "finish", no_argument, NULL, OPT_FINISH },
	{ "split", no_argument, NULL, OPT_SPLIT },
	{ "delete-source", no_argument, NULL, OPT_DELETE },
	{ "pid", required_argument, NULL, OPT_PID },
	{ "bitrate", required_argument, NULL, OPT_BITRATE },
	{ "group", required_argument, NULL, OPT_GROUP },
	{ "finest", required_argument, NULL, OPT_FINEST },
	{ "file-limit", required_argument, NULL, OPT_FILE_LIMIT },
	{ "reserve", required_argument, NULL, OPT_RESERVE },
	{ "part-limit", required_argument, NULL, OPT_PART_LIMIT },
	{ "help", no_argument, NULL, OPT_HELP },
	{ "version", no_argument, NULL, OPT_VERSION },
	{ 0 },
};

int64_t options_number(const char *s)
{
	char *end;
	double v;

	if (*s < '0' || *s > '9')
		return -1;
	v = strtod(s, &end);
	if (*end == 'k')
		v *= 1e3, end++;
	else if (*end == 'M')
		v *= 1e6, end++;
	else if (*end == 'G')
		v *= 1e9, end++;
	return *end || !(v < 1e18) ? -1 : (int64_t)(v + 0.5);
}

static bool number(const char *what, int64_t least, int64_t most, int64_t *out)
{
	int64_t v = options_number(optarg);

	if (v < least || v > most) {
		note("--%s %s: must be %lld to %lld", what, optarg, (long long)least,
		     (long long)most);
		return false;
	}
	*out = v;
	return true;
}

bool options_read(struct options *o, int argc, char **argv)
{
	bool good = true;
	int64_t v = 0;
	int c;

	*o = (struct options){
		.what = DO_RECORD, .bitrate = BITRATE_USUAL, .group = 120, .finest = 18,
		.part_limit = PART_LIMIT,
	};
	optind = 1;
	while (good && (c = getopt_long(argc, argv, "", names, NULL)) != -1) {
		switch (c) {
		case OPT_FINISH: o->what = DO_FINISH; break;
		case OPT_SPLIT: o->split = true; break;
		case OPT_DELETE: o->delete_source = true; break;
		case OPT_HELP: o->what = DO_HELP; return true;
		case OPT_VERSION: o->what = DO_VERSION; return true;
		case OPT_PID:
			good = number("pid", 1, INT_MAX, &v);
			o->game = (int)v;
			break;
		case OPT_BITRATE:
			good = number("bitrate", BITRATE_LEAST, BITRATE_MOST, &v);
			o->bitrate = (int)v;
			break;
		case OPT_GROUP:
			good = number("group", 1, 300, &v);
			o->group = (int)v;
			break;
		case OPT_FINEST:
			good = number("finest", 10, 40, &v);
			o->finest = (int)v;
			break;
		case OPT_FILE_LIMIT:
			good = number("file-limit", 1000, INT64_MAX, &o->file_limit);
			break;
		case OPT_RESERVE:
			good = number("reserve", 1, INT64_MAX, &o->reserve);
			break;
		case OPT_PART_LIMIT:
			good = number("part-limit", 1000, INT64_MAX, &o->part_limit);
			break;
		default:
			return false;
		}
	}
	if (!good)
		return false;
	if (argc - optind != 1) {
		note("one file is needed, see --help");
		return false;
	}
	o->path = argv[optind];
	if (strlen(o->path) < 5 || strcmp(o->path + strlen(o->path) - 4, ".mkv")) {
		note("%s: the name has to end in .mkv", o->path);
		return false;
	}
	if (o->what != DO_FINISH && (o->split || o->delete_source)) {
		note("--split and --delete-source go with --finish");
		return false;
	}
	return true;
}
