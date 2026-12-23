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
#define NO_END (INT64_MAX / 2)

/* The MP4 clock of the picture: 60 Hz is a whole number of these */
#define TICKS 90000

/* Picture and sound take turns of this long, which keeps the MP4's table small */
#define TURN_SECONDS 0.5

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

/* The recording's sound as AAC. It is made once, from start to end, and each MP4
 * gets its own stretch of it. */
struct voice {
	const struct source *src;
	AVCodecContext *flac, *aac;
	AVFrame *heard, *frame;
	int64_t at;		/* samples heard so far */
	struct packets made;	/* timed in samples of the source */
};

/* One MP4 being made of a stretch of the source */
struct part {
	const struct source *src;
	AVFormatContext *out;
	int64_t start;		/* the stretch's first sample in the source */
	int64_t end;		/* and the one after its last; NO_END: all there is */
	int64_t due;		/* the next picture's regular place; -1: none yet */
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

/* What it means that nothing more could be read. The end of the file, also one that
 * broke off in the middle, is good; a card that can't be read isn't: there may be
 * more, and the recording must not be taken for finished. */
static int read_end(const struct source *s, int r)
{
	if (s->in->pb && s->in->pb->error < 0 && s->in->pb->error != AVERROR_EOF)
		return s->in->pb->error;
	return r == AVERROR(EIO) || r == AVERROR(ENOMEM) ? r : 0;
}

/* ---- The sound ---- */

static int voice_open(struct voice *v, const struct source *s)
{
	const AVCodec *flac = avcodec_find_decoder(AV_CODEC_ID_FLAC);
	const AVCodec *aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
	int r;

	*v = (struct voice){ .src = s };
	v->flac = avcodec_alloc_context3(flac);
	v->aac = avcodec_alloc_context3(aac);
	v->heard = av_frame_alloc();
	v->frame = av_frame_alloc();
	if (!v->flac || !v->aac || !v->heard || !v->frame)
		return AVERROR(ENOMEM);
	r = avcodec_parameters_to_context(v->flac, s->in->streams[s->sound]->codecpar);
	if (r >= 0)
		r = avcodec_open2(v->flac, flac, NULL);
	if (r < 0)
		return r;
	v->aac->sample_fmt = AV_SAMPLE_FMT_FLTP;
	v->aac->sample_rate = SOUND_RATE;
	v->aac->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
	v->aac->bit_rate = AAC_RATE;
	v->aac->time_base = (AVRational){ 1, SOUND_RATE };
	v->aac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	av_opt_set(v->aac->priv_data, "aac_coder", "fast", 0);
	r = avcodec_open2(v->aac, aac, NULL);
	if (r < 0)
		return r;
	v->frame->format = AV_SAMPLE_FMT_FLTP;
	v->frame->sample_rate = SOUND_RATE;
	v->frame->nb_samples = AAC_FRAME;
	av_channel_layout_copy(&v->frame->ch_layout, &v->aac->ch_layout);
	r = av_frame_get_buffer(v->frame, 0);
	v->frame->nb_samples = 0;
	return r;
}

static void voice_close(struct voice *v)
{
	avcodec_free_context(&v->flac);
	avcodec_free_context(&v->aac);
	av_frame_free(&v->heard);
	av_frame_free(&v->frame);
	drop(&v->made, v->made.n);
	free(v->made.p);
}

/* Encodes the frame; end: and gets what the encoder still has */
static int voice_encode(struct voice *v, bool end)
{
	AVFrame *f = v->frame;
	AVPacket *p;
	int r = 0;

	if (f->nb_samples) {
		f->pts = v->at - f->nb_samples;
		r = avcodec_send_frame(v->aac, f);
		f->nb_samples = 0;
	}
	if (r >= 0 && end)
		r = avcodec_send_frame(v->aac, NULL);
	while (r >= 0) {
		p = av_packet_alloc();
		if (!p)
			return AVERROR(ENOMEM);
		r = avcodec_receive_packet(v->aac, p);
		if (r < 0) {
			av_packet_free(&p);
			return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
		}
		r = put(&v->made, p);
	}
	return r;
}

/* data NULL: silence */
static int voice_add(struct voice *v, const int16_t *data, int64_t frames)
{
	int r = 0;

	while (frames > 0 && r >= 0) {
		int had = v->frame->nb_samples, n = AAC_FRAME - had;

		if (n > frames)
			n = (int)frames;
		v->frame->nb_samples = AAC_FRAME;
		r = av_frame_make_writable(v->frame);
		v->frame->nb_samples = had + n;
		if (r < 0)
			break;
		for (int c = 0; c < 2; c++) {
			float *to = (float *)(void *)v->frame->data[c] + had;

			for (int i = 0; i < n; i++)
				to[i] = data ? data[2 * i + c] / 32768.0f : 0;
		}
		data = data ? data + 2 * n : NULL;
		frames -= n;
		v->at += n;
		if (had + n == AAC_FRAME)
			r = voice_encode(v, false);
	}
	return r;
}

static int voice_hear(struct voice *v, const AVPacket *in)
{
	int64_t at = place(v->src, in, SOUND_RATE), skip;
	AVFrame *f = v->heard;
	int r;

	/* A piece that got damaged is left out, and silent */
	if (avcodec_send_packet(v->flac, in) < 0)
		return 0;
	while ((r = avcodec_receive_frame(v->flac, f)) >= 0) {
		if (f->format != AV_SAMPLE_FMT_S16 || f->ch_layout.nb_channels != 2)
			return AVERROR_INVALIDDATA;
		/* The pieces follow on from each other. Their times are in whole
		 * milliseconds, so those only count when something is missing. */
		if (llabs(at - v->at) < SOUND_RATE / 50)
			at = v->at;
		r = voice_add(v, NULL, at - v->at);
		skip = v->at - at;
		if (r >= 0)
			r = voice_add(v, (const int16_t *)(void *)f->data[0] + 2 * skip,
				      f->nb_samples - skip);
		if (r < 0)
			return r;
		at = v->at;
	}
	return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
}

/* ---- One MP4 ---- */

/* table: room to keep for the MP4's table, in front of everything else, so that a
 * clip starts to play while it is still being loaded. 0: not known. Then it is
 * put there at the end, by moving all the rest. */
static int part_begin(struct part *t, const struct source *s, const struct voice *v,
		      const char *scratch, int64_t start, int64_t end, int64_t table)
{
	AVStream *in = s->in->streams[s->picture], *st;
	AVDictionary *opt = NULL;
	const AVDictionaryEntry *e;
	int r;

	*t = (struct part){ .src = s, .start = start, .end = end, .due = -1 };
	r = avformat_alloc_output_context2(&t->out, NULL, "mp4", scratch);
	if (r >= 0)
		r = avio_open(&t->out->pb, scratch, AVIO_FLAG_WRITE);
	if (r < 0)
		return r;
	st = avformat_new_stream(t->out, NULL);
	if (!st || avcodec_parameters_copy(st->codecpar, in->codecpar) < 0)
		return AVERROR(ENOMEM);
	st->codecpar->codec_tag = 0;
	st->time_base = (AVRational){ 1, TICKS };
	st->avg_frame_rate = in->avg_frame_rate;
	st->sample_aspect_ratio = (AVRational){ 1, 1 };
	st = avformat_new_stream(t->out, NULL);
	if (!st || avcodec_parameters_from_context(st->codecpar, v->aac) < 0)
		return AVERROR(ENOMEM);
	st->time_base = v->aac->time_base;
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

static int part_write(struct part *t, const AVPacket *in, int stream, int64_t at,
		      int64_t length, int per_second)
{
	AVPacket *p = av_packet_clone(in);
	int r;

	if (!p)
		return AVERROR(ENOMEM);
	p->stream_index = stream;
	p->pts = p->dts = at;
	p->duration = length;
	av_packet_rescale_ts(p, (AVRational){ 1, per_second }, t->out->streams[stream]->time_base);
	r = av_write_frame(t->out, p);
	av_packet_free(&p);
	return r;
}

static int part_picture(struct part *t, const AVPacket *in)
{
	int64_t period = llrint(t->src->period * TICKS);
	int64_t at = place(t->src, in, TICKS) - av_rescale(t->start, TICKS, SOUND_RATE);

	/* Matroska counts in milliseconds. Undo that: a picture that is about where
	 * the one before it makes you expect it, is there. */
	if (at < 0)
		at = 0;
	if (t->due >= 0 && llabs(at - t->due) <= 3 * TICKS / 1000)
		at = t->due;
	else if (t->due >= 0 && at <= t->due - period)
		at = t->due - period + 1;
	t->due = at + period;
	return part_write(t, in, 0, at, period, TICKS);
}

/* Does a piece of AAC belong to a stretch? Each lies over half of the one before
 * it and half of the one after, so a stretch in the middle of the sound begins
 * with one more piece. A player decodes it but doesn't play it: the MP4 says how
 * much to leave out, to the sample. */
static bool in_stretch(const AVPacket *p, int64_t start, int64_t end)
{
	return p->pts + 2 * AAC_FRAME > start && p->pts < end;
}

static int part_sound(struct part *t, const AVPacket *in)
{
	int64_t length = t->end - in->pts;

	if (!in_stretch(in, t->start, t->end))
		return 0;
	if (length > in->duration)
		length = in->duration;
	return part_write(t, in, 1, in->pts - t->start, length, SOUND_RATE);
}

/* Finishes the file, or gives it up when something went wrong before (r < 0) */
static int part_end(struct part *t, const char *scratch, int r)
{
	int fd;

	if (r >= 0)
		r = av_write_trailer(t->out);
	if (t->out && t->out->pb) {
		int closed = avio_closep(&t->out->pb);

		if (r >= 0)
			r = closed;
	}
	avformat_free_context(t->out);
	if (r >= 0) {
		fd = open(scratch, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || sync_file(fd))
			r = AVERROR(errno);
		if (fd >= 0)
			close(fd);
	}
	return r < 0 ? r : 0;
}

/* The most an MP4's table takes: every picture with a length of its own, and a
 * turn of each stream every TURN_SECONDS */
static int64_t table_room(double pictures, double seconds)
{
	return 4096 + (int64_t)(pictures * 13 + seconds * (SOUND_RATE / AAC_FRAME * 5 +
							   2 / TURN_SECONDS * 24));
}

/* ---- All of it in one file ---- */

static int make_whole(const struct source *s, const char *scratch)
{
	double seconds = s->in->duration > 0 ? (double)s->in->duration / AV_TIME_BASE : 0;
	int64_t turn = 0;
	AVPacket *p = av_packet_alloc();
	bool begun = false;
	struct part t = { 0 };
	struct voice v;
	int r = voice_open(&v, s);

	if (r >= 0)
		r = part_begin(&t, s, &v, scratch, 0, NO_END,
			       seconds > 0 ? table_room(seconds / s->period + 60, seconds + 1) : 0);
	while (r >= 0 && p) {
		bool end;

		r = av_read_frame(s->in, p);
		end = r < 0;
		if (end) {
			r = read_end(s, r);
			if (r >= 0)
				r = voice_encode(&v, true);
		} else if (p->stream_index == s->picture) {
			begun = true;
			r = part_picture(&t, p);
		} else if (p->stream_index == s->sound) {
			r = voice_hear(&v, p);
		}
		if (end || v.at >= turn) {
			for (int i = 0; i < v.made.n && r >= 0; i++)
				r = part_sound(&t, v.made.p[i]);
			drop(&v.made, v.made.n);
			turn = v.at + (int64_t)(TURN_SECONDS * SOUND_RATE);
		}
		av_packet_unref(p);
		if (end)
			break;
	}
	av_packet_free(&p);
	voice_close(&v);
	r = part_end(&t, scratch, r);
	return r >= 0 && !begun ? AVERROR_INVALIDDATA : r;
}

/* ---- Parts ---- */

struct group {
	int first;		/* its key frame in the list of pictures */
	int64_t at, bytes;	/* its place in samples, and its size */
};

/* What is read but not yet in a part */
struct ahead {
	struct packets pictures;
	struct voice voice;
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

/* Is there one more group than had, and all of the sound up to where it begins?
 * A piece of the recording's sound can be a little behind its picture. */
static bool group_begun(const struct source *s, const struct ahead *a, int had)
{
	const struct packets *made = &a->voice.made;
	int64_t at;

	if (a->n <= had)
		return false;
	at = a->g[a->n - 1].at;
	return (made->n && made->p[made->n - 1]->pts >= at) ||
	       place(s, a->pictures.p[a->pictures.n - 1], SOUND_RATE) > at + SOUND_RATE;
}

/* Reads on until one more group has begun, so that the ones before it are whole */
static int read_group(const struct source *s, struct ahead *a)
{
	int r = 0, had = a->n;

	while (r >= 0 && !a->eof && !group_begun(s, a, had)) {
		AVPacket *p = av_packet_alloc();
		bool key;

		if (!p)
			return AVERROR(ENOMEM);
		r = av_read_frame(s->in, p);
		if (r < 0) {
			av_packet_free(&p);
			a->eof = true;
			r = read_end(s, r);
			return r < 0 ? r : voice_encode(&a->voice, true);
		}
		key = p->flags & AV_PKT_FLAG_KEY;
		if (p->stream_index == s->picture && (a->n || key)) {
			if (key)
				r = group_add(a, a->n || a->pictures.n ? place(s, p, SOUND_RATE) : 0);
			if (r >= 0) {
				a->g[a->n - 1].bytes += p->size;
				r = put(&a->pictures, p);
				continue;
			}
		} else if (p->stream_index == s->sound) {
			r = voice_hear(&a->voice, p);
		}
		av_packet_free(&p);
	}
	return r;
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

static int64_t groups_table(const struct source *s, const struct ahead *a, int count)
{
	return table_room(group_pictures(a, count),
			  (double)(groups_end(s, a, count) - a->g[0].at) / SOUND_RATE + 1);
}

/* How large the first count groups are as an MP4 */
static int64_t part_size(const struct source *s, const struct ahead *a, int count)
{
	int64_t bytes = groups_table(s, a, count) + 256, end = groups_end(s, a, count);
	const struct packets *made = &a->voice.made;

	for (int i = 0; i < count; i++)
		bytes += a->g[i].bytes;
	for (int i = 0; i < made->n; i++)
		if (in_stretch(made->p[i], a->g[0].at, end))
			bytes += made->p[i]->size;
	return bytes;
}

static int make_part(const struct source *s, const struct ahead *a, int count, const char *scratch)
{
	const struct packets *made = &a->voice.made;
	int64_t end = groups_end(s, a, count), turn = a->g[0].at;
	struct part t;
	int k = 0, r = part_begin(&t, s, &a->voice, scratch, a->g[0].at, end, groups_table(s, a, count));

	for (int i = 0; i < group_pictures(a, count) && r >= 0; i++) {
		int64_t at = place(s, a->pictures.p[i], SOUND_RATE);

		if (at >= turn) {
			turn += (int64_t)(TURN_SECONDS * SOUND_RATE);
			for (; k < made->n && made->p[k]->pts < turn && r >= 0; k++)
				r = part_sound(&t, made->p[k]);
		}
		if (r >= 0)
			r = part_picture(&t, a->pictures.p[i]);
	}
	for (; k < made->n && r >= 0; k++)
		r = part_sound(&t, made->p[k]);
	return part_end(&t, scratch, r);
}

static void groups_done(const struct source *s, struct ahead *a, int count)
{
	int64_t end = groups_end(s, a, count);
	struct packets *made = &a->voice.made;
	int pictures = group_pictures(a, count), k = 0;

	while (k < made->n && !in_stretch(made->p[k], end, NO_END))
		k++;
	drop(made, k);
	drop(&a->pictures, pictures);
	a->n -= count;
	memmove(a->g, a->g + count, sizeof(*a->g) * (size_t)a->n);
	for (int i = 0; i < a->n; i++)
		a->g[i].first -= pictures;
}

static int scratch_name(char *out, size_t size, const char *path, int part)
{
	char tail[24] = "";

	if (part)
		snprintf(tail, sizeof(tail), "-part%d", part);
	return name_with(out, size, path, tail, ".mp4.part") ? 0 : AVERROR(EINVAL);
}

/* Returns how many parts it made */
static int make_parts(const struct source *s)
{
	struct ahead a = { 0 };
	char scratch[4096];
	int parts = 0, r = voice_open(&a.voice, s);

	while (r >= 0 && parts < MOST_PARTS) {
		int count = 0;

		/* As many groups as fit, and at least one */
		do {
			while (r >= 0 && !a.eof && a.n < count + 2)
				r = read_group(s, &a);
			if (r < 0 || count >= a.n || (count && part_size(s, &a, count + 1) > s->limit))
				break;
			count++;
		} while (true);
		if (r < 0 || !count)
			break;
		r = scratch_name(scratch, sizeof(scratch), s->path, ++parts);
		if (r >= 0)
			r = make_part(s, &a, count, scratch);
		if (r >= 0)
			groups_done(s, &a, count);
	}
	/* No recording is long enough for that, but the source may go after this */
	if (r >= 0 && a.n)
		r = AVERROR(EFBIG);
	voice_close(&a.voice);
	drop(&a.pictures, a.pictures.n);
	free(a.pictures.p);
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
	char name[4096], tail[24];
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
	char scratch[4096], name[4096], tail[24] = "";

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
	char scratch[4096], name[4096], tail[24], why[128];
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
