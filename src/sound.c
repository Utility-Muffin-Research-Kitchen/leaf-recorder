/* SPDX-License-Identifier: MIT */
#include "sound.h"

#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util.h"

/* A game has one stream. A few more is a game that starts another program. */
#define STREAMS_MOST 8
#define PIECE_MS 20

/* How often it asks how much of the game's sound waits: not in step with the
 * game or the output, or it would always find the same part of the up and down */
#define ASK_MS(n) (50 + (n) * 17 % 43)

/* What PulseAudio can't say: how much sound a program keeps back itself, less the
 * time that its picture takes to the screen. In ms, with Leaf's settings, measured
 * by how far a beep came after its flash, or a menu's click after its cursor. The
 * name is a part of the one that PulseAudio has; any other program gets 0. */
static const struct {
	const char *program;
	int ms;
} keeps[] = {
	{ "RetroArch", -12 },
	{ "drastic", 28 },
	{ "dsperate", 70 },
	{ "flycast", 120 },
	{ "mupen64plus", 155 },
	{ "yabasanshiro", 90 },
};

struct tap {
	struct sound *s;
	uint32_t input;		/* the game's stream, by PulseAudio's number */
	int64_t keeps;		/* ns, see above */
	pa_stream *stream;	/* NULL: this one is free */
	struct track *track;
};

struct sound {
	struct timeline *tl;
	pid_t game;
	pa_threaded_mainloop *loop;
	pa_context *context;
	pa_time_event *retry, *ask;
	unsigned int asked;
	struct tap tap[STREAMS_MOST];
	bool said;		/* that there is no PulseAudio */
};

static void context_open(struct sound *s);

bool process_from(pid_t pid, pid_t parent)
{
	for (int depth = 0; pid > 1 && depth < 64; depth++) {
		char name[64], text[512], *p;
		size_t n;
		FILE *f;
		int up;

		if (pid == parent)
			return true;
		snprintf(name, sizeof(name), "/proc/%d/stat", (int)pid);
		f = fopen(name, "r");
		if (!f)
			return false;
		n = fread(text, 1, sizeof(text) - 1, f);
		fclose(f);
		text[n] = '\0';
		/* "12 (a name) S 1 ...", and the name can hold anything */
		p = strrchr(text, ')');
		if (!p || sscanf(p + 1, " %*c %d", &up) != 1)
			return false;
		pid = up;
	}
	return pid == parent;
}

static void untap(struct tap *t)
{
	if (!t->stream)
		return;
	pa_stream_set_state_callback(t->stream, NULL, NULL);
	pa_stream_set_read_callback(t->stream, NULL, NULL);
	pa_stream_disconnect(t->stream);
	pa_stream_unref(t->stream);
	t->stream = NULL;
	track_end(t->track);
}

static void on_data(pa_stream *stream, size_t bytes, void *arg)
{
	struct tap *t = arg;
	int64_t now = now_ns();
	const void *data;

	while (pa_stream_readable_size(stream) > 0) {
		if (pa_stream_peek(stream, &data, &bytes) < 0 || !bytes)
			return;
		/* No data is a hole, as long as it says */
		track_push(t->track, now, data, (int)(bytes / 4));
		pa_stream_drop(stream);
	}
}

static void on_input(pa_context *c, const pa_sink_input_info *i, int end, void *arg);

static void on_tap_state(pa_stream *stream, void *arg)
{
	struct tap *t = arg;
	pa_operation *o;

	if (PA_STREAM_IS_GOOD(pa_stream_get_state(stream)))
		return;
	/* The game's stream ended, or it moved to another output, headphones say.
	 * Then it is still there under the same number. */
	untap(t);
	o = pa_context_get_sink_input_info(t->s->context, t->input, on_input, t->s);
	if (o)
		pa_operation_unref(o);
}

static void on_waiting(pa_context *c, const pa_sink_input_info *i, int end, void *arg)
{
	struct tap *t = arg;

	(void)c;
	/* While it stands still, nothing goes up or down */
	if (!end && i && t->stream && t->input == i->index && !i->corked)
		track_behind(t->track, now_ns(), (int64_t)i->buffer_usec * 1000 + t->keeps);
}

static void on_ask(pa_mainloop_api *api, pa_time_event *e, const struct timeval *tv, void *arg)
{
	struct sound *s = arg;
	pa_operation *o;

	(void)api;
	(void)tv;
	for (struct tap *t = s->tap; t < s->tap + STREAMS_MOST; t++) {
		if (!t->stream)
			continue;
		o = pa_context_get_sink_input_info(s->context, t->input, on_waiting, t);
		if (o)
			pa_operation_unref(o);
	}
	pa_context_rttime_restart(s->context, e, pa_rtclock_now() +
				  ASK_MS(s->asked++) * PA_USEC_PER_MSEC);
}

static int64_t keeps_back(const pa_sink_input_info *i)
{
	const char *name = pa_proplist_gets(i->proplist, PA_PROP_APPLICATION_NAME);

	for (size_t k = 0; name && k < sizeof(keeps) / sizeof(*keeps); k++)
		if (strstr(name, keeps[k].program))
			return keeps[k].ms * NS_PER_MS;
	return 0;
}

static bool wanted(const struct sound *s, const pa_sink_input_info *i)
{
	const char *pid = pa_proplist_gets(i->proplist, PA_PROP_APPLICATION_PROCESS_ID);
	const char *name = pa_proplist_gets(i->proplist, PA_PROP_APPLICATION_PROCESS_BINARY);

	if (s->game)
		return pid && process_from((pid_t)atoi(pid), s->game);
	return !name || strncmp(name, "jawaka", 6);
}

static void on_input(pa_context *c, const pa_sink_input_info *i, int end, void *arg)
{
	static const pa_sample_spec spec = {
		.format = PA_SAMPLE_S16LE, .rate = SOUND_RATE, .channels = 2,
	};
	const pa_buffer_attr piece = {
		.maxlength = (uint32_t)-1, .tlength = (uint32_t)-1, .prebuf = (uint32_t)-1,
		.minreq = (uint32_t)-1, .fragsize = SOUND_RATE / 1000 * PIECE_MS * 4,
	};
	struct sound *s = arg;
	struct tap *spare = NULL;

	if (end || !i || !wanted(s, i))
		return;
	for (struct tap *t = s->tap; t < s->tap + STREAMS_MOST; t++) {
		if (!t->stream)
			spare = spare ? spare : t;
		else if (t->input == i->index)
			return;
	}
	if (!spare)
		return;
	spare->track = track_new(s->tl);
	if (!spare->track)
		return;
	spare->input = i->index;
	spare->keeps = keeps_back(i);
	spare->stream = pa_stream_new(c, "recording", &spec, NULL);
	if (!spare->stream) {
		track_end(spare->track);
		return;
	}
	pa_stream_set_state_callback(spare->stream, on_tap_state, spare);
	pa_stream_set_read_callback(spare->stream, on_data, spare);
	/* No PA_STREAM_ADJUST_LATENCY: that would make the game's output work in
	 * smaller pieces, which costs time and can make the game's sound crackle */
	if (pa_stream_set_monitor_stream(spare->stream, i->index) < 0 ||
	    pa_stream_connect_record(spare->stream, NULL, &piece, PA_STREAM_NOFLAGS) < 0) {
		note("sound: %s", pa_strerror(pa_context_errno(c)));
		untap(spare);
	}
}

static void on_event(pa_context *c, pa_subscription_event_type_t type, uint32_t index, void *arg)
{
	struct sound *s = arg;
	pa_operation *o = NULL;

	if ((type & PA_SUBSCRIPTION_EVENT_TYPE_MASK) != PA_SUBSCRIPTION_EVENT_REMOVE)
		o = pa_context_get_sink_input_info(c, index, on_input, s);
	if (o)
		pa_operation_unref(o);
}

static void on_retry(pa_mainloop_api *api, pa_time_event *e, const struct timeval *tv, void *arg)
{
	struct sound *s = arg;

	(void)tv;
	api->time_free(e);
	s->retry = NULL;
	context_open(s);
}

static void on_context(pa_context *c, void *arg)
{
	struct sound *s = arg;
	pa_mainloop_api *api = pa_threaded_mainloop_get_api(s->loop);
	pa_context_state_t state = pa_context_get_state(c);
	pa_operation *o;
	struct timeval t;

	if (state == PA_CONTEXT_READY) {
		s->said = false;
		pa_context_set_subscribe_callback(c, on_event, s);
		o = pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SINK_INPUT, NULL, NULL);
		if (o)
			pa_operation_unref(o);
		o = pa_context_get_sink_input_info_list(c, on_input, s);
		if (o)
			pa_operation_unref(o);
	} else if (!PA_CONTEXT_IS_GOOD(state) && !s->retry) {
		if (!s->said)
			note("sound: %s; trying again", pa_strerror(pa_context_errno(c)));
		s->said = true;
		for (int i = 0; i < STREAMS_MOST; i++)
			untap(&s->tap[i]);
		pa_gettimeofday(&t);
		s->retry = api->time_new(api, pa_timeval_add(&t, PA_USEC_PER_SEC), on_retry, s);
	}
}

static void context_close(struct sound *s)
{
	if (s->ask)
		pa_threaded_mainloop_get_api(s->loop)->time_free(s->ask);
	s->ask = NULL;
	if (!s->context)
		return;
	pa_context_set_state_callback(s->context, NULL, NULL);
	pa_context_disconnect(s->context);
	pa_context_unref(s->context);
	s->context = NULL;
}

static void context_open(struct sound *s)
{
	context_close(s);
	s->context = pa_context_new(pa_threaded_mainloop_get_api(s->loop), "leaf-recorder");
	if (!s->context)
		return;
	pa_context_set_state_callback(s->context, on_context, s);
	pa_context_connect(s->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL);
	s->ask = pa_context_rttime_new(s->context, pa_rtclock_now(), on_ask, s);
}

static void on_start(pa_mainloop_api *api, void *arg)
{
	(void)api;
	(void)arg;
	/* A piece that is picked up late does no harm, see track_start() */
	stand_back();
}

struct sound *sound_start(struct timeline *tl, pid_t game)
{
	struct sound *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->tl = tl;
	s->game = game;
	for (int i = 0; i < STREAMS_MOST; i++)
		s->tap[i].s = s;
	s->loop = pa_threaded_mainloop_new();
	if (!s->loop) {
		free(s);
		return NULL;
	}
	pa_threaded_mainloop_lock(s->loop);
	pa_mainloop_api_once(pa_threaded_mainloop_get_api(s->loop), on_start, NULL);
	context_open(s);
	pa_threaded_mainloop_start(s->loop);
	pa_threaded_mainloop_unlock(s->loop);
	return s;
}

void sound_stop(struct sound *s)
{
	if (!s)
		return;
	pa_threaded_mainloop_lock(s->loop);
	for (int i = 0; i < STREAMS_MOST; i++)
		untap(&s->tap[i]);
	if (s->retry)
		pa_threaded_mainloop_get_api(s->loop)->time_free(s->retry);
	context_close(s);
	pa_threaded_mainloop_unlock(s->loop);
	pa_threaded_mainloop_stop(s->loop);
	pa_threaded_mainloop_free(s->loop);
	free(s);
}
