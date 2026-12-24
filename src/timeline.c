/* SPDX-License-Identifier: MIT */
#include "timeline.h"

#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <stdlib.h>
#include <string.h>

/* 10.9 s: how long the writer may be held up by the card before sound is lost */
#define RING (1 << 19)

/* A track further off than this isn't pulled along any more but moved */
#define JUMP (SOUND_RATE / 25)

/* The last 4 s of a track say how early its pieces can be */
#define SPAN_NS (100 * NS_PER_MS)
#define SPANS 40

/* How far the sound is behind goes up with every piece the game makes and down
 * with every one that is played, so it takes the average of a while */
#define READINGS 64
#define READINGS_NS (2 * NS_PER_SEC)

#define FADE (SOUND_RATE / 200)

struct piece {
	struct piece *next;
	int64_t at, offset;
	int frames;
	int16_t data[];
};

struct span {
	int64_t number, offset;
};

struct reading {
	int64_t at, ns;
};

struct track {
	struct track *next;
	struct timeline *tl;
	struct SwrContext *swr;
	struct piece *head, *tail;
	int64_t got;		/* samples received */
	int64_t laid;		/* samples received and laid down */
	struct span span[SPANS];
	struct reading reading[READINGS];
	int64_t readings;	/* so far; the newest is reading[(readings - 1) % READINGS] */
	int64_t pos;		/* the next sample's place, CLOCK_MONOTONIC in samples */
	bool placed, ended;
};

struct timeline {
	pthread_mutex_t lock;
	struct rec_clock *clock;
	struct track *tracks;
	int64_t read;		/* CLOCK_MONOTONIC in samples: given out up to here */
	int64_t taken;
	bool open;		/* read has a value */
	int16_t ring[RING][2];
};

static int64_t samples_to_ns(int64_t n)
{
	return n / SOUND_RATE * NS_PER_SEC + n % SOUND_RATE * NS_PER_SEC / SOUND_RATE;
}

static int16_t clip(int v)
{
	return v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : (int16_t)v;
}

struct timeline *timeline_new(struct rec_clock *clock)
{
	struct timeline *tl = calloc(1, sizeof(*tl));

	if (!tl)
		return NULL;
	tl->clock = clock;
	pthread_mutex_init(&tl->lock, NULL);
	return tl;
}

/* Everything up to a place is done with */
static void ring_skip(struct timeline *tl, int64_t to)
{
	if (to - tl->read >= RING)
		memset(tl->ring, 0, sizeof(tl->ring));
	else
		for (int64_t i = tl->read; i < to; i++)
			memset(tl->ring[i & (RING - 1)], 0, sizeof(tl->ring[0]));
	if (to > tl->read)
		tl->read = to;
}

static void ring_add(struct timeline *tl, int64_t pos, const int16_t *data, int frames)
{
	struct stretch s;

	if (!tl->open) {
		/* The recording may already run, and is silent up to here */
		tl->read = clock_stretch(tl->clock, 0, &s) ? s.from : pos;
		tl->open = true;
	}
	/* In a pause nobody reads, so make room: the last second is kept, since
	 * the recording may be told to go on a moment from now */
	if (!clock_stretch(tl->clock, tl->read, &s))
		ring_skip(tl, pos + frames - SOUND_RATE);
	else if (tl->read < s.from)
		ring_skip(tl, s.from);
	for (int i = 0; i < frames; i++, pos++) {
		int16_t *r = tl->ring[pos & (RING - 1)];

		if (pos < tl->read || pos >= tl->read + RING)
			continue;
		r[0] = clip(r[0] + data[2 * i]);
		r[1] = clip(r[1] + data[2 * i + 1]);
	}
}

struct track *track_new(struct timeline *tl)
{
	AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
	struct track *t = calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	t->tl = tl;
	if (swr_alloc_set_opts2(&t->swr, &stereo, AV_SAMPLE_FMT_S16, SOUND_RATE, &stereo,
				AV_SAMPLE_FMT_S16, SOUND_RATE, 0, NULL) < 0 ||
	    av_opt_set_int(t->swr, "swr_flags", SWR_FLAG_RESAMPLE, 0) < 0 ||
	    av_opt_set_int(t->swr, "filter_size", 16, 0) < 0 || swr_init(t->swr) < 0) {
		swr_free(&t->swr);
		free(t);
		return NULL;
	}
	for (int i = 0; i < SPANS; i++)
		t->span[i].number = -1;
	pthread_mutex_lock(&tl->lock);
	t->next = tl->tracks;
	tl->tracks = t;
	pthread_mutex_unlock(&tl->lock);
	return t;
}

/* How long after a steady stream's first sample each later one is due, is known.
 * So a piece that arrived at time at with the last sample got says the first one
 * was at offset, or before: a piece can be late but not early. */
static void span_add(struct track *t, const struct piece *p)
{
	struct span *s = &t->span[p->at / SPAN_NS % SPANS];

	if (s->number != p->at / SPAN_NS) {
		s->number = p->at / SPAN_NS;
		s->offset = p->offset;
	} else if (p->offset < s->offset) {
		s->offset = p->offset;
	}
}

void track_push(struct track *t, int64_t at, const int16_t *data, int frames)
{
	struct piece *p;

	if (frames <= 0)
		return;
	p = malloc(sizeof(*p) + (size_t)frames * 4);
	pthread_mutex_lock(&t->tl->lock);
	t->got += frames;
	if (p) {
		p->next = NULL;
		p->at = at;
		p->offset = at - samples_to_ns(t->got);
		p->frames = frames;
		if (data)
			memcpy(p->data, data, (size_t)frames * 4);
		else
			memset(p->data, 0, (size_t)frames * 4);
		if (t->tail)
			t->tail->next = p;
		else
			t->head = p;
		t->tail = p;
		span_add(t, p);
	}
	pthread_mutex_unlock(&t->tl->lock);
}

void track_behind(struct track *t, int64_t at, int64_t ns)
{
	pthread_mutex_lock(&t->tl->lock);
	t->reading[t->readings++ % READINGS] = (struct reading){ at, ns };
	pthread_mutex_unlock(&t->tl->lock);
}

void track_end(struct track *t)
{
	pthread_mutex_lock(&t->tl->lock);
	t->ended = true;
	pthread_mutex_unlock(&t->tl->lock);
}

/* When the stream's first sample was played, by its pieces of the last 4 s */
static int64_t track_start(struct track *t)
{
	int64_t now = t->tail->at / SPAN_NS, best = INT64_MAX, ahead = INT64_MAX;

	for (int i = 0; i < SPANS; i++)
		if (t->span[i].number >= 0 && t->span[i].number > now - SPANS &&
		    t->span[i].offset < best)
			best = t->span[i].offset;
	for (struct piece *p = t->head; p; p = p->next)
		if (p->offset < ahead)
			ahead = p->offset;
	/* From here on they all come later than they used to: the stream stood
	 * still for a while. What was before no longer says anything. */
	if (ahead - best > 20 * NS_PER_MS) {
		for (int i = 0; i < SPANS; i++)
			t->span[i].number = -1;
		for (struct piece *p = t->head; p; p = p->next)
			span_add(t, p);
		best = ahead;
	}
	return best;
}

/* How long before it was played a sample is laid down */
static int64_t track_early(const struct track *t)
{
	int64_t n = t->readings < READINGS ? t->readings : READINGS, sum = 0, count = 0, early;
	int64_t newest = n ? t->reading[(t->readings - 1) % READINGS].at : 0;

	for (int64_t i = 0; i < n; i++) {
		if (t->reading[i].at > newest - READINGS_NS) {
			sum += t->reading[i].ns;
			count++;
		}
	}
	early = count ? sum / count : 0;
	return early < 0 ? 0 : early > TRACK_EARLY_NS ? TRACK_EARLY_NS : early;
}

static void track_lay(struct track *t, struct piece *p)
{
	int64_t place = ns_to_samples(track_start(t) - track_early(t) + samples_to_ns(t->laid)), off;
	const uint8_t *in = (const uint8_t *)p->data;
	int frames = p->frames, n, pull, most;

	t->laid += p->frames;
	off = place - (t->pos + swr_get_delay(t->swr, SOUND_RATE));
	if (!t->placed || off > JUMP) {
		swr_init(t->swr);
		t->pos = place;
		t->placed = true;
	} else if (off < -JUMP) {
		/* Already laid that far: leave out what would lie on top of it */
		n = -off < frames ? (int)-off : frames;
		in += n * 4;
		frames -= n;
	} else if (off > 1 || off < -1) {
		/* At most half a percent faster or slower, which nobody hears */
		most = frames / 200 + 1;
		pull = (int)(off / 8 + (off > 0 ? 1 : -1));
		pull = pull > most ? most : pull < -most ? -most : pull;
		swr_set_compensation(t->swr, pull, frames);
	}
	while (frames > 0) {
		int16_t out[2 * 1100];
		uint8_t *o = (uint8_t *)out;

		n = frames < 1024 ? frames : 1024;
		frames -= n;
		n = swr_convert(t->swr, &o, 1100, &in, n);
		in += 1024 * 4;
		if (n <= 0)
			break;
		ring_add(t->tl, t->pos, out, n);
		t->pos += n;
	}
}

static void track_free(struct track *t)
{
	struct piece *p, *next;

	for (p = t->head; p; p = next) {
		next = p->next;
		free(p);
	}
	swr_free(&t->swr);
	free(t);
}

void timeline_run(struct timeline *tl, int64_t now)
{
	struct track **at, *t;
	struct piece *p;

	pthread_mutex_lock(&tl->lock);
	for (at = &tl->tracks; (t = *at);) {
		while ((p = t->head) && (t->ended || p->at + TRACK_WAIT_NS <= now)) {
			track_lay(t, p);
			t->head = p->next;
			if (!t->head)
				t->tail = NULL;
			free(p);
		}
		if (t->ended) {
			*at = t->next;
			track_free(t);
		} else {
			at = &t->next;
		}
	}
	pthread_mutex_unlock(&tl->lock);
}

/* From 0 at a cut to 1 at 5 ms from it */
static int faded(int v, int64_t from_cut)
{
	return from_cut < FADE ? (int)(v * from_cut / FADE) : v;
}

int timeline_take(struct timeline *tl, int64_t until, int16_t *out, int max)
{
	struct stretch s;
	int n = 0;

	pthread_mutex_lock(&tl->lock);
	while (n < max && tl->taken < until) {
		if (!clock_stretch(tl->clock, tl->open ? tl->read : 0, &s))
			break;
		if (!tl->open || tl->read < s.from) {
			if (!tl->open)
				tl->read = s.from;
			tl->open = true;
			ring_skip(tl, s.from);
		}
		for (; n < max && tl->taken < until && tl->read < s.to; n++, tl->taken++, tl->read++) {
			int16_t *r = tl->ring[tl->read & (RING - 1)];

			for (int c = 0; c < 2; c++) {
				out[2 * n + c] = (int16_t)faded(faded(r[c], tl->read - s.from),
								s.to - tl->read);
				r[c] = 0;
			}
		}
	}
	pthread_mutex_unlock(&tl->lock);
	return n;
}

int64_t timeline_taken(const struct timeline *tl)
{
	return tl->taken;
}

void timeline_free(struct timeline *tl)
{
	struct track *t, *next;

	if (!tl)
		return;
	for (t = tl->tracks; t; t = next) {
		next = t->next;
		track_free(t);
	}
	free(tl);
}
