/* SPDX-License-Identifier: MIT */
#include "finish.h"

#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "files.h"
#include "util.h"

#define AAC_RATE 128000
#define AAC_FRAME 1024
#define MOST_PARTS 999

/* The MP4 clock of the picture: 60 Hz is a whole number of these */
#define TICKS 90000

/* Picture and sound take turns of this long, which keeps the MP4's table small */
#define TURN (TICKS / 2)

struct packets {
	AVPacket **p;
	int n, room;
};

struct source {
	const char *path;
	AVFormatContext *in;
	int picture, sound;	/* stream numbers */
	double period;		/* one picture, in seconds */
	int64_t limit;
};

/* One MP4 being made of a stretch of the source */
struct part {
	const struct source *src;
	char scratch[4096];
	AVFormatContext *out;
	AVCodecContext *flac, *aac;
	AVFrame *heard, *frame;
	struct packets ready;	/* sound that waits for its turn */
	int64_t start;		/* the stretch's first sample in the source */
	int64_t end;		/* and the one after its last; INT64_MAX: all there is */
	int64_t at;		/* the next sample to encode, counted from start */
	int64_t due;		/* the next picture's regular place; -1: none yet */
	int64_t turn;		/* when it is the sound's turn again */
};

static int put(struct packets *l, AVPacket *p)
{
	AVPacket **more;

	if (!p)
		return AVERROR(ENOMEM);
	if (l->n == l->room) {
		more = realloc(l->p, sizeof(*more) * (size_t)(l->room ? 2 * l->room : 64));
		if (!more) {
			av_packet_free(&p);
			return AVERROR(ENOMEM);
		}
		l->p = more;
		l->room = l->room ? 2 * l->room : 64;
	}
	l->p[l->n++] = p;
	return 0;
}

static void drop(struct packets *l, int count)
{
	for (int i = 0; i < count; i++)
		av_packet_free(&l->p[i]);
	l->n -= count;
	if (l->n)
		memmove(l->p, l->p + count, sizeof(*l->p) * (size_t)l->n);
}

static int64_t place(const struct source *s, const AVPacket *p, int per_second)
{
	return av_rescale_q(p->pts, s->in->streams[p->stream_index]->time_base,
			    (AVRational){ 1, per_second });
}

/* ---- One MP4 ---- */

static int part_streams(struct part *t)
{
	const struct source *s = t->src;
	const AVCodec *flac = avcodec_find_decoder(AV_CODEC_ID_FLAC);
	const AVCodec *aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
	AVStream *in = s->in->streams[s->picture], *st = avformat_new_stream(t->out, NULL);
	int r;

	if (!st || (r = avcodec_parameters_copy(st->codecpar, in->codecpar)) < 0)
		return AVERROR(ENOMEM);
	st->codecpar->codec_tag = 0;
	st->time_base = (AVRational){ 1, TICKS };
	st->avg_frame_rate = in->avg_frame_rate;
	st->sample_aspect_ratio = (AVRational){ 1, 1 };

	st = avformat_new_stream(t->out, NULL);
	t->flac = avcodec_alloc_context3(flac);
	t->aac = avcodec_alloc_context3(aac);
	t->heard = av_frame_alloc();
	t->frame = av_frame_alloc();
	if (!st || !t->flac || !t->aac || !t->heard || !t->frame)
		return AVERROR(ENOMEM);
	r = avcodec_parameters_to_context(t->flac, s->in->streams[s->sound]->codecpar);
	if (r >= 0)
		r = avcodec_open2(t->flac, flac, NULL);
	if (r < 0)
		return r;
	t->aac->sample_fmt = AV_SAMPLE_FMT_FLTP;
	t->aac->sample_rate = SOUND_RATE;
	t->aac->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
	t->aac->bit_rate = AAC_RATE;
	t->aac->time_base = (AVRational){ 1, SOUND_RATE };
	t->aac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	av_opt_set(t->aac->priv_data, "aac_coder", "fast", 0);
	r = avcodec_open2(t->aac, aac, NULL);
	if (r >= 0)
		r = avcodec_parameters_from_context(st->codecpar, t->aac);
	st->time_base = t->aac->time_base;
	if (r < 0)
		return r;
	t->frame->format = AV_SAMPLE_FMT_FLTP;
	t->frame->sample_rate = SOUND_RATE;
	t->frame->nb_samples = AAC_FRAME;
	av_channel_layout_copy(&t->frame->ch_layout, &t->aac->ch_layout);
	r = av_frame_get_buffer(t->frame, 0);
	t->frame->nb_samples = 0;
	return r;
}

/* table: room to keep for the MP4's table, in front of everything else, so that a
 * clip starts to play while it is still being loaded. 0: not known. Then it is
 * put there at the end, by moving all the rest. */
static int part_begin(struct part *t, const struct source *s, const char *scratch,
		      int64_t start, int64_t end, int64_t table)
{
	AVDictionary *opt = NULL;
	const AVDictionaryEntry *e;
	int r;

	*t = (struct part){ .src = s, .start = start, .end = end, .due = -1, .turn = TURN };
	snprintf(t->scratch, sizeof(t->scratch), "%s", scratch);
	r = avformat_alloc_output_context2(&t->out, NULL, "mp4", scratch);
	if (r >= 0)
		r = avio_open(&t->out->pb, scratch, AVIO_FLAG_WRITE);
	if (r >= 0)
		r = part_streams(t);
	if (r < 0)
		return r;
	e = av_dict_get(s->in->metadata, "creation_time", NULL, 0);
	if (e)
		av_dict_set(&t->out->metadata, "creation_time", e->value, 0);
	if (table)
		av_dict_set_int(&opt, "moov_size", table, 0);
	else
		av_dict_set(&opt, "movflags", "+faststart", 0);
	r = avformat_write_header(t->out, &opt);
	av_dict_free(&opt);
	return r < 0 ? r : 0;
}

static int sound_turn(struct part *t)
{
	int r = 0;

	for (int i = 0; i < t->ready.n && r >= 0; i++)
		r = av_write_frame(t->out, t->ready.p[i]);
	drop(&t->ready, t->ready.n);
	return r;
}

static int part_picture(struct part *t, const AVPacket *in)
{
	const struct source *s = t->src;
	int64_t period = llrint(s->period * TICKS);
	int64_t at = place(s, in, TICKS) - av_rescale(t->start, TICKS, SOUND_RATE);
	AVPacket *p;
	int r = 0;

	/* Matroska counts in milliseconds. Undo that: a picture that is about where
	 * the one before it makes you expect it, is there. */
	if (at < 0)
		at = 0;
	if (t->due >= 0 && llabs(at - t->due) <= 3 * TICKS / 1000)
		at = t->due;
	else if (t->due >= 0 && at <= t->due - period)
		at = t->due - period + 1;
	t->due = at + period;
	if (at >= t->turn) {
		r = sound_turn(t);
		t->turn = at + TURN;
	}
	p = av_packet_clone(in);
	if (!p)
		return AVERROR(ENOMEM);
	p->stream_index = 0;
	p->pts = p->dts = at;
	p->duration = period;
	av_packet_rescale_ts(p, (AVRational){ 1, TICKS }, t->out->streams[0]->time_base);
	if (r >= 0)
		r = av_write_frame(t->out, p);
	av_packet_free(&p);
	return r;
}

/* Sends the sound frame; end: and what the encoder still has */
static int sound_encode(struct part *t, bool end)
{
	AVFrame *f = t->frame;
	AVPacket *p;
	int r = 0;

	if (f->nb_samples) {
		f->pts = t->at - f->nb_samples;
		r = avcodec_send_frame(t->aac, f);
		f->nb_samples = 0;
	}
	if (r >= 0 && end)
		r = avcodec_send_frame(t->aac, NULL);
	while (r >= 0) {
		p = av_packet_alloc();
		if (!p)
			return AVERROR(ENOMEM);
		r = avcodec_receive_packet(t->aac, p);
		if (r < 0) {
			av_packet_free(&p);
			return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
		}
		p->stream_index = 1;
		av_packet_rescale_ts(p, t->aac->time_base, t->out->streams[1]->time_base);
		r = put(&t->ready, p);
	}
	return r;
}

/* data NULL: silence */
static int sound_add(struct part *t, const int16_t *data, int64_t frames)
{
	int r = 0;

	while (frames > 0 && r >= 0) {
		int had = t->frame->nb_samples, n = AAC_FRAME - had;

		if (n > frames)
			n = (int)frames;
		t->frame->nb_samples = AAC_FRAME;
		r = av_frame_make_writable(t->frame);
		t->frame->nb_samples = had + n;
		if (r < 0)
			break;
		for (int c = 0; c < 2; c++) {
			float *to = (float *)(void *)t->frame->data[c] + had;

			for (int i = 0; i < n; i++)
				to[i] = data ? data[2 * i + c] / 32768.0f : 0;
		}
		data = data ? data + 2 * n : NULL;
		frames -= n;
		t->at += n;
		if (had + n == AAC_FRAME)
			r = sound_encode(t, false);
	}
	return r;
}

static int part_sound(struct part *t, const AVPacket *in)
{
	int64_t at = place(t->src, in, SOUND_RATE), skip, n;
	AVFrame *f = t->heard;
	int r = avcodec_send_packet(t->flac, in);

	/* A piece that got damaged is left out, and silent */
	if (r < 0)
		return 0;
	while ((r = avcodec_receive_frame(t->flac, f)) >= 0) {
		if (f->format != AV_SAMPLE_FMT_S16 || f->ch_layout.nb_channels != 2)
			return AVERROR_INVALIDDATA;
		/* The pieces follow on from each other. Their times are in whole
		 * milliseconds, so they only count when something is missing. */
		if (llabs(at - t->start - t->at) < SOUND_RATE / 50 && t->at)
			at = t->start + t->at;
		if (at > t->start + t->at)
			r = sound_add(t, NULL, (at < t->end ? at : t->end) - t->start - t->at);
		skip = t->start + t->at - at;
		n = f->nb_samples - skip;
		if (n > t->end - at - skip)
			n = t->end - at - skip;
		if (r >= 0 && n > 0)
			r = sound_add(t, (const int16_t *)(void *)f->data[0] + 2 * skip, n);
		at += f->nb_samples;
		if (r < 0)
			return r;
	}
	return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
}

/* Finishes the file, or gives it up when something went wrong before (r < 0) */
static int part_end(struct part *t, int r)
{
	int fd;

	if (r >= 0)
		r = sound_encode(t, true);
	if (r >= 0)
		r = sound_turn(t);
	if (r >= 0)
		r = av_write_trailer(t->out);
	if (t->out && t->out->pb) {
		int closed = avio_closep(&t->out->pb);

		if (r >= 0)
			r = closed;
	}
	avformat_free_context(t->out);
	avcodec_free_context(&t->flac);
	avcodec_free_context(&t->aac);
	av_frame_free(&t->heard);
	av_frame_free(&t->frame);
	drop(&t->ready, t->ready.n);
	free(t->ready.p);
	if (r >= 0) {
		fd = open(t->scratch, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || sync_file(fd))
			r = AVERROR(errno);
		if (fd >= 0)
			close(fd);
	}
	return r;
}

/* The most an MP4's table takes, with a picture's place in time of its own each */
static int64_t table_room(double pictures, double seconds)
{
	return 4096 + (int64_t)(pictures * 13 + seconds * (SOUND_RATE / AAC_FRAME * 5 + 4 * 24));
}

/* ---- All of it in one file ---- */

static int make_whole(const struct source *s, const char *scratch)
{
	double seconds = s->in->duration > 0 ? (double)s->in->duration / AV_TIME_BASE : 0;
	AVPacket *p = av_packet_alloc();
	bool begun = false;
	struct part t;
	int r = part_begin(&t, s, scratch, 0, INT64_MAX,
			   seconds > 0 ? table_room(seconds / s->period + 60, seconds + 1) : 0);

	while (r >= 0 && p && av_read_frame(s->in, p) >= 0) {
		if (p->stream_index == s->picture) {
			begun = true;
			r = part_picture(&t, p);
		} else if (p->stream_index == s->sound) {
			r = part_sound(&t, p);
		}
		av_packet_unref(p);
	}
	av_packet_free(&p);
	r = part_end(&t, r);
	return r >= 0 && !begun ? AVERROR_INVALIDDATA : r;
}

/* ---- Parts ---- */

struct group {
	int first;		/* its key frame in the list of pictures */
	int64_t at, bytes;	/* its place in samples, and its size */
};

/* What is read but not yet in a part */
struct ahead {
	struct packets pictures, sounds;
	struct group *g;
	int n, room;
	bool eof;
};

static int group_add(struct ahead *a, int64_t at)
{
	struct group *more;

	if (a->n == a->room) {
		more = realloc(a->g, sizeof(*more) * (size_t)(a->room + 64));
		if (!more)
			return AVERROR(ENOMEM);
		a->g = more;
		a->room += 64;
	}
	a->g[a->n++] = (struct group){ .first = a->pictures.n, .at = at };
	return 0;
}

/* Reads on until one more group has begun, so that the last but one is whole */
static int read_group(const struct source *s, struct ahead *a)
{
	int r, had = a->n;

	while (a->n == had && !a->eof) {
		AVPacket *p = av_packet_alloc();

		if (!p)
			return AVERROR(ENOMEM);
		if (av_read_frame(s->in, p) < 0) {
			av_packet_free(&p);
			a->eof = true;
			break;
		}
		if (p->stream_index == s->sound) {
			r = put(&a->sounds, p);
		} else if (p->stream_index != s->picture ||
			   (!a->n && !(p->flags & AV_PKT_FLAG_KEY))) {
			av_packet_free(&p);
			continue;
		} else {
			r = p->flags & AV_PKT_FLAG_KEY ?
				    group_add(a, a->n ? place(s, p, SOUND_RATE) : 0) : 0;
			if (r < 0) {
				av_packet_free(&p);
				return r;
			}
			a->g[a->n - 1].bytes += p->size;
			r = put(&a->pictures, p);
		}
		if (r < 0)
			return r;
	}
	return 0;
}

static int64_t groups_end(const struct source *s, const struct ahead *a, int count)
{
	if (count < a->n)
		return a->g[count].at;
	return place(s, a->pictures.p[a->pictures.n - 1], SOUND_RATE) +
	       llrint(s->period * SOUND_RATE);
}

static int group_pictures(const struct ahead *a, int count)
{
	return count < a->n ? a->g[count].first : a->pictures.n;
}

/* What the first count groups will take as an MP4, or a little more */
static int64_t part_size(const struct source *s, const struct ahead *a, int count)
{
	double seconds = (double)(groups_end(s, a, count) - a->g[0].at) / SOUND_RATE;
	int64_t bytes = table_room(group_pictures(a, count), seconds + 1);

	for (int i = 0; i < count; i++)
		bytes += a->g[i].bytes;
	return bytes + (int64_t)((seconds + 0.5) * AAC_RATE / 8 * 1.03);
}

static int make_part(const struct source *s, const struct ahead *a, int count, const char *scratch)
{
	int pictures = group_pictures(a, count), i = 0, k = 0;
	int64_t end = groups_end(s, a, count);
	double seconds = (double)(end - a->g[0].at) / SOUND_RATE;
	struct part t;
	int r = part_begin(&t, s, scratch, a->g[0].at, count < a->n ? end : INT64_MAX,
			   table_room(pictures, seconds + 1));

	/* In the order of their times, as they are in the source */
	while (r >= 0 && (i < pictures || k < a->sounds.n)) {
		int64_t sound = k < a->sounds.n ? place(s, a->sounds.p[k], SOUND_RATE) : INT64_MAX;

		if (i < pictures && place(s, a->pictures.p[i], SOUND_RATE) <= sound)
			r = part_picture(&t, a->pictures.p[i++]);
		else if (sound < t.end)
			r = part_sound(&t, a->sounds.p[k++]);
		else
			break;
	}
	while (r >= 0 && i < pictures)
		r = part_picture(&t, a->pictures.p[i++]);
	return part_end(&t, r);
}

static void groups_done(const struct source *s, struct ahead *a, int count)
{
	int64_t end = groups_end(s, a, count);
	int pictures = group_pictures(a, count), k = 0;

	/* The piece of sound that goes over the edge is needed on both sides */
	while (k + 1 < a->sounds.n && place(s, a->sounds.p[k + 1], SOUND_RATE) <= end)
		k++;
	drop(&a->sounds, k);
	drop(&a->pictures, pictures);
	a->n -= count;
	memmove(a->g, a->g + count, sizeof(*a->g) * (size_t)a->n);
	for (int i = 0; i < a->n; i++)
		a->g[i].first -= pictures;
}

static int scratch_name(char *out, size_t size, const char *path, int part)
{
	char tail[16] = "";

	if (part)
		snprintf(tail, sizeof(tail), "-part%d", part);
	return name_with(out, size, path, tail, ".mp4.part") ? 0 : AVERROR(EINVAL);
}

/* Returns how many parts it made */
static int make_parts(const struct source *s)
{
	struct ahead a = { 0 };
	char scratch[4096];
	struct stat st;
	int parts = 0, r = read_group(s, &a);

	while (r >= 0 && a.n) {
		int count = 1;

		/* All that fits: the last group read isn't whole until the end */
		while (r >= 0 && !a.eof && a.n < 2)
			r = read_group(s, &a);
		while (r >= 0) {
			while (r >= 0 && !a.eof && a.n < count + 2)
				r = read_group(s, &a);
			if (r < 0 || count >= a.n || part_size(s, &a, count + 1) > s->limit)
				break;
			count++;
		}
		if (r < 0 || parts == MOST_PARTS)
			break;
		r = scratch_name(scratch, sizeof(scratch), s->path, ++parts);
		for (; r >= 0; count--) {
			r = make_part(s, &a, count, scratch);
			if (r < 0 || count == 1 || stat(scratch, &st) || st.st_size <= s->limit)
				break;
		}
		if (r >= 0)
			groups_done(s, &a, count);
	}
	drop(&a.pictures, a.pictures.n);
	drop(&a.sounds, a.sounds.n);
	free(a.pictures.p);
	free(a.sounds.p);
	free(a.g);
	return r < 0 ? r : parts ? parts : AVERROR_INVALIDDATA;
}

/* ---- */

static bool newer(const char *path, const struct stat *than, int64_t limit)
{
	struct stat st;

	return !stat(path, &st) && st.st_size && st.st_mtime >= than->st_mtime &&
	       (!limit || st.st_size <= limit);
}

/* The files made of this recording before. Their first name comes last, so when
 * it is there, all of them are. */
static int made_before(const char *path, const struct stat *source, int64_t limit)
{
	char name[4096], tail[16];
	int n = 0;

	if (name_with(name, sizeof(name), path, "", ".mp4") && newer(name, source, limit)) {
		say("made %s", name);
		return 1;
	}
	while (limit && n < MOST_PARTS) {
		snprintf(tail, sizeof(tail), "-part%d", n + 1);
		if (!name_with(name, sizeof(name), path, tail, ".mp4") ||
		    !newer(name, source, 0))
			break;
		say("made %s", name);
		n++;
	}
	return n;
}

static int source_open(struct source *s)
{
	int r = avformat_open_input(&s->in, s->path, av_find_input_format("matroska"), NULL);
	AVRational rate;

	if (r < 0)
		return r;
	s->picture = s->sound = -1;
	for (unsigned i = 0; i < s->in->nb_streams; i++) {
		AVCodecParameters *par = s->in->streams[i]->codecpar;

		if (par->codec_id == AV_CODEC_ID_H264 && s->picture < 0)
			s->picture = (int)i;
		else if (par->codec_id == AV_CODEC_ID_FLAC && par->sample_rate == SOUND_RATE &&
			 s->sound < 0)
			s->sound = (int)i;
	}
	if (s->picture < 0 || s->sound < 0)
		return AVERROR_INVALIDDATA;
	rate = s->in->streams[s->picture]->avg_frame_rate;
	s->period = rate.num > 0 && rate.den > 0 ? av_q2d(av_inv_q(rate)) : 1 / 60.0;
	return 0;
}

static void remove_scratch(const char *path)
{
	char name[4096];

	for (int i = 0; i <= MOST_PARTS; i++)
		if (scratch_name(name, sizeof(name), path, i) || (unlink(name) && i > 1))
			break;
}

static int name_them(const char *path, int parts, bool split)
{
	char scratch[4096], name[4096], tail[16] = "";

	/* From the last to the first: when the first is there, all of them are */
	for (int i = parts; i > 0; i--) {
		if (parts > 1)
			snprintf(tail, sizeof(tail), "-part%d", i);
		if (scratch_name(scratch, sizeof(scratch), path, split ? i : 0) ||
		    !name_with(name, sizeof(name), path, tail, ".mp4") || rename(scratch, name))
			return AVERROR(errno);
	}
	sync_folder_of(path);
	return 0;
}

enum finish_result finish(const char *path, int64_t limit, bool delete_source)
{
	struct source s = { .path = path, .limit = limit };
	char scratch[4096], name[4096], tail[16], why[128];
	struct stat st;
	int r, fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || fstat(fd, &st)) {
		note("%s: %s", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return FINISH_FAILED;
	}
	if (flock(fd, LOCK_SH | LOCK_NB) && errno == EWOULDBLOCK) {
		note("%s: still being recorded", path);
		close(fd);
		return FINISH_BUSY;
	}
	if (scratch_name(scratch, sizeof(scratch), path, 0) < 0) {
		note("%s: not a recording (.mkv)", path);
		close(fd);
		return FINISH_FAILED;
	}
	r = made_before(path, &st, limit);
	if (!r) {
		remove_scratch(path);
		r = source_open(&s);
		if (r >= 0)
			r = limit ? make_parts(&s) : make_whole(&s, scratch);
		/* The table didn't fit: a length that isn't true. Do without it. */
		if (r < 0 && !limit && s.in && s.in->duration > 0 && r != AVERROR(ENOSPC) &&
		    av_seek_frame(s.in, -1, 0, AVSEEK_FLAG_BACKWARD) >= 0) {
			s.in->duration = 0;
			r = make_whole(&s, scratch);
		}
		if (r == 0 && !limit)
			r = 1;
		if (r > 0) {
			int parts = r;

			r = name_them(path, parts, limit > 0);
			for (int i = 1; i <= parts && r >= 0; i++) {
				tail[0] = '\0';
				if (parts > 1)
					snprintf(tail, sizeof(tail), "-part%d", i);
				name_with(name, sizeof(name), path, tail, ".mp4");
				say("made %s", name);
			}
		}
		avformat_close_input(&s.in);
		if (r < 0) {
			remove_scratch(path);
			note("%s: %s", path, av_make_error_string(why, sizeof(why), r));
			close(fd);
			return FINISH_FAILED;
		}
	}
	close(fd);
	if (delete_source) {
		if (unlink(path)) {
			note("%s: %s", path, strerror(errno));
			return FINISH_FAILED;
		}
		sync_folder_of(path);
	}
	return FINISH_OK;
}
