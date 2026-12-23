/* SPDX-License-Identifier: MIT */
/* leaf-recorder: records what the screen shows and the game plays. See README.md. */
#include <errno.h>
#include <libavutil/log.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "clock.h"
#include "encoder.h"
#include "finish.h"
#include "options.h"
#include "screen.h"
#include "sound.h"
#include "timeline.h"
#include "util.h"
#include "writer.h"

enum { EXIT_GOOD, EXIT_FAILED, EXIT_USAGE, EXIT_NO_ENCODER, EXIT_NO_ROOM, EXIT_BUSY };

static const char help[] =
	"leaf-recorder [--bitrate RATE] [--pid PROCESS] FILE.mkv\n"
	"    Records the screen and the game's sound until it gets SIGTERM or SIGINT.\n"
	"    SIGUSR1 pauses, SIGUSR2 goes on.\n"
	"    --bitrate RATE   bits a second for the picture, such as 4M or 2.5M\n"
	"    --pid PROCESS    only the sound of this process and what it started\n"
	"                     (otherwise all sound that isn't Leaf's own)\n"
	"leaf-recorder --finish [--split] [--delete-source] FILE.mkv\n"
	"    Makes FILE.mp4 of a recording.\n"
	"    --split          FILE-part1.mp4 and so on, each under 10 MB\n"
	"    --delete-source  remove FILE.mkv when that worked\n"
	"leaf-recorder --version\n";

struct recorder {
	const struct options *o;
	int signals;
	struct screen *screen;
	struct encoder *encoder;
	struct rec_clock clock;
	struct timeline *timeline;
	struct sound *sound;
	struct writer *writer;
	bool stop, paused, running;	/* running: the recording's clock does */
	bool started;
	int64_t last;			/* when the last picture appeared */
	int64_t awake;			/* when it last came round */
	int64_t taken, left_out;
};

static bool on_encoded(void *to, uint8_t *data, size_t len, bool key, int64_t at)
{
	struct recorder *r = to;

	if (writer_put(r->writer, data, len, key, at))
		return true;
	note("the card is too slow");
	return false;
}

/* The recording stands still from here: every picture so far goes into it */
static bool hold(struct recorder *r)
{
	int64_t turn = llrint(NS_PER_SEC / screen_rate(r->screen)), now = now_ns();

	if (!r->running)
		return true;
	r->running = false;
	/* Nothing happened for a while: the device slept, and that is no part of it */
	if (now - r->awake > NS_PER_SEC)
		now = r->awake;
	/* A screen that is off shows nothing, but the sound goes on */
	clock_stop(&r->clock, now - r->last > 4 * turn ? now : r->last + turn);
	return encoder_drain(r->encoder, on_encoded, r);
}

/* Waits up to wait_ms for a signal. False: the encoder is stuck. */
static bool obey(struct recorder *r, int wait_ms)
{
	struct pollfd p = { .fd = r->signals, .events = POLLIN };
	struct signalfd_siginfo s;

	while (poll(&p, 1, wait_ms) > 0 && read(r->signals, &s, sizeof(s)) == sizeof(s)) {
		wait_ms = 0;
		if (s.ssi_signo == SIGUSR1 && !r->paused) {
			r->paused = true;
			if (!hold(r))
				return false;
			say("paused");
		} else if (s.ssi_signo == SIGUSR2 && r->paused) {
			r->paused = false;
			say("resumed");
		} else if (s.ssi_signo != SIGUSR1 && s.ssi_signo != SIGUSR2) {
			r->stop = true;
		}
	}
	return true;
}

static bool stay_awake(struct recorder *r)
{
	int64_t now = now_ns();

	if (now - r->awake > NS_PER_SEC && !hold(r))
		return false;
	r->awake = now;
	clock_awake(&r->clock, now);
	return true;
}

static bool take_picture(struct recorder *r)
{
	int64_t shown = screen_wait(r->screen);
	bool key;
	int i;

	if (!stay_awake(r))
		return false;
	key = !r->running;
	if (!encoder_collect(r->encoder, on_encoded, r))
		return false;
	if (shown < 0 || shown <= r->last)
		return true;
	i = encoder_spare(r->encoder);
	if (i < 0 || writer_behind(r->writer)) {
		r->left_out++;
		return true;
	}
	if (!screen_draw(r->screen, i))
		return true;
	if (!r->running) {
		clock_go(&r->clock, shown);
		r->running = true;
	}
	r->last = shown;
	r->taken++;
	key |= writer_wants_key(r->writer);
	return encoder_send(r->encoder, i, clock_at(&r->clock, ns_to_samples(shown)), key);
}

/* Until it is told to stop, the card is full or something breaks */
static const char *run(struct recorder *r)
{
	while (!r->stop) {
		if (!obey(r, r->paused ? 200 : 0) || (!r->paused && !take_picture(r)))
			return "failed";
		if (r->taken && !r->started) {
			say("recording %s", r->o->path);
			r->started = true;
		}
		switch (writer_state(r->writer)) {
		case WRITER_OK: break;
		case WRITER_FULL: return "card-full";
		case WRITER_FAILED: return "failed";
		}
	}
	return "stopped";
}

static struct encoder *open_encoder(const struct encoder_config *cfg, bool *missing)
{
	struct encoder *e = encoder_open(cfg, missing);

	/* xylem loads its driver when somebody wants it */
	if (!e && *missing && !system("/usr/sbin/xylem-video on encoder >/dev/null"))
		e = encoder_open(cfg, missing);
	if (!e && *missing)
		note("this system has no video encoder");
	return e;
}

static int setup(struct recorder *r)
{
	const struct options *o = r->o;
	struct encoder_config ec = { .bitrate = o->bitrate, .group = o->group, .finest = o->finest };
	struct writer_config wc = {
		.path = o->path, .file_limit = o->file_limit, .reserve = o->reserve,
		.clock = &r->clock,
	};
	bool missing;

	if (writer_no_room(o->path, o->reserve)) {
		note("%s: there is not enough room", o->path);
		return EXIT_NO_ROOM;
	}
	r->screen = screen_open();
	if (!r->screen)
		return EXIT_FAILED;
	screen_size(r->screen, &ec.width, &ec.height);
	ec.fps = screen_rate(r->screen);
	r->encoder = open_encoder(&ec, &missing);
	if (!r->encoder)
		return missing ? EXIT_NO_ENCODER : EXIT_FAILED;
	for (int i = 0; i < PICTURES; i++)
		if (!screen_target(r->screen, i, encoder_picture(r->encoder, i)))
			return EXIT_FAILED;
	/* The first one takes the GPU longer, so that isn't one of the recording's */
	if (screen_wait(r->screen) >= 0)
		screen_draw(r->screen, 0);
	clock_init(&r->clock);
	r->timeline = timeline_new(&r->clock);
	if (!r->timeline)
		return EXIT_FAILED;
	wc.width = ec.width;
	wc.height = ec.height;
	wc.fps = ec.fps;
	wc.sound = r->timeline;
	r->writer = writer_new(&wc);
	if (!r->writer)
		return EXIT_FAILED;
	r->sound = sound_start(r->timeline, o->game);
	if (!r->sound || !writer_start(r->writer))
		return EXIT_FAILED;
	/* This thread has to look at the screen at the right moment. It needs very
	 * little time for that, so the game doesn't notice. */
	setpriority(PRIO_PROCESS, 0, -10);
	return EXIT_GOOD;
}

static double cpu_seconds(void)
{
	struct rusage u;

	getrusage(RUSAGE_SELF, &u);
	return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) +
	       (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static int record(const struct options *o)
{
	struct recorder r = { .o = o };
	struct writer_result done = { 0 };
	const char *how = "failed";
	double cpu;
	int64_t began;
	sigset_t set;
	int code;

	/* From the first moment on, so that none gets lost while it starts */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	r.signals = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	code = r.signals < 0 ? EXIT_FAILED : setup(&r);
	cpu = cpu_seconds();
	began = now_ns();
	if (code == EXIT_GOOD) {
		how = run(&r);
		if (!hold(&r))
			how = "failed";
		cpu = cpu_seconds() - cpu;
		began = now_ns() - began;
	}
	if (r.writer && !writer_finish(r.writer, &done))
		how = "failed";
	if (code == EXIT_GOOD) {
		note("%.1f s, %lld pictures, %lld left out, %.1f MB in %d file%s, %.1f%% of a core",
		     (double)done.samples / SOUND_RATE, (long long)done.pictures,
		     (long long)r.left_out, (double)done.bytes / 1e6, done.files,
		     done.files == 1 ? "" : "s", 100 * cpu / ((double)began / 1e9));
		if (!strcmp(how, "failed"))
			code = EXIT_FAILED;
	}
	sound_stop(r.sound);
	timeline_free(r.timeline);
	/* The screen has the encoder's memory in use, so it goes first */
	screen_close(r.screen);
	encoder_close(r.encoder);
	if (r.signals >= 0)
		close(r.signals);
	say("finished %s", code == EXIT_NO_ENCODER ? "no-encoder" :
			   code == EXIT_NO_ROOM	   ? "card-full" : how);
	return code;
}

int main(int argc, char **argv)
{
	struct options o;

	if (!options_read(&o, argc, argv))
		return EXIT_USAGE;
	/* Whoever started it may be gone; the recording goes on */
	signal(SIGPIPE, SIG_IGN);
	av_log_set_level(AV_LOG_ERROR);
	/* The GPU's driver prints its version on standard output */
	if (o.what == DO_RECORD && !say_alone())
		return EXIT_FAILED;
	switch (o.what) {
	case DO_HELP:
		fputs(help, stdout);
		return EXIT_GOOD;
	case DO_VERSION:
		say("leaf-recorder %s", VERSION);
		return EXIT_GOOD;
	case DO_FINISH:
		/* A game may be running */
		if (nice(10) < 0)
			errno = 0;
		switch (finish(o.path, o.split ? o.part_limit : 0, o.delete_source)) {
		case FINISH_OK: return EXIT_GOOD;
		case FINISH_BUSY: return EXIT_BUSY;
		case FINISH_FAILED: return EXIT_FAILED;
		}
		return EXIT_FAILED;
	case DO_RECORD:
		return record(&o);
	}
	return EXIT_USAGE;
}
