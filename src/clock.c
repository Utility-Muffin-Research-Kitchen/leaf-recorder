/* SPDX-License-Identifier: MIT */
#include "clock.h"

#include <string.h>

void clock_init(struct rec_clock *c)
{
	memset(c, 0, sizeof(*c));
	pthread_mutex_init(&c->lock, NULL);
}

static struct stretch *newest(struct rec_clock *c)
{
	return c->count ? &c->s[(c->count - 1) % STRETCHES] : NULL;
}

void clock_go(struct rec_clock *c, int64_t ns)
{
	int64_t at = ns_to_samples(ns);
	struct stretch *n, s = { .from = at, .to = INT64_MAX };

	pthread_mutex_lock(&c->lock);
	n = newest(c);
	if (!n || n->to != INT64_MAX) {
		if (n) {
			s.base = n->base + (n->to - n->from);
			if (s.from < n->to)
				s.from = n->to;
		}
		c->s[c->count++ % STRETCHES] = s;
	}
	pthread_mutex_unlock(&c->lock);
}

void clock_stop(struct rec_clock *c, int64_t ns)
{
	struct stretch *n;
	int64_t at = ns_to_samples(ns);

	pthread_mutex_lock(&c->lock);
	n = newest(c);
	if (n && n->to == INT64_MAX)
		n->to = at > n->from ? at : n->from;
	pthread_mutex_unlock(&c->lock);
}

void clock_awake(struct rec_clock *c, int64_t ns)
{
	pthread_mutex_lock(&c->lock);
	c->awake = ns_to_samples(ns);
	pthread_mutex_unlock(&c->lock);
}

bool clock_stretch(struct rec_clock *c, int64_t mono, struct stretch *out)
{
	int64_t i;
	bool found = false;

	pthread_mutex_lock(&c->lock);
	i = c->count > STRETCHES ? c->count - STRETCHES : 0;
	for (; i < c->count && !found; i++) {
		*out = c->s[i % STRETCHES];
		found = mono < out->to;
	}
	pthread_mutex_unlock(&c->lock);
	return found;
}

int64_t clock_at(struct rec_clock *c, int64_t mono)
{
	struct stretch s;

	if (!clock_stretch(c, mono, &s) || mono < s.from)
		return -1;
	return s.base + (mono - s.from);
}

int64_t clock_before(struct rec_clock *c, int64_t mono)
{
	int64_t i, before = 0;

	pthread_mutex_lock(&c->lock);
	i = c->count > STRETCHES ? c->count - STRETCHES : 0;
	for (; i < c->count; i++) {
		const struct stretch *s = &c->s[i % STRETCHES];

		int64_t to = s->to == INT64_MAX && c->awake ? c->awake : s->to;

		if (mono > s->from && to > s->from)
			before = s->base + ((mono < to ? mono : to) - s->from);
	}
	pthread_mutex_unlock(&c->lock);
	return before;
}

int64_t clock_length(struct rec_clock *c)
{
	struct stretch *n;
	int64_t len = 0;

	pthread_mutex_lock(&c->lock);
	n = newest(c);
	if (n)
		len = n->base + (n->to == INT64_MAX ? 0 : n->to - n->from);
	pthread_mutex_unlock(&c->lock);
	return len;
}
