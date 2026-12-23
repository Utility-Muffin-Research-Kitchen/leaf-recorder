/* SPDX-License-Identifier: MIT */
#include "writer.h"

#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include "files.h"
#include "h264.h"
#include "util.h"

/* Encoded pictures that may wait for the card. A quarter of it is about five
 * seconds at 8 Mbit/s, and more is a card that won't catch up soon. */
#define QUEUE_MOST (24 << 20)
#define QUEUE_BEHIND (QUEUE_MOST / 4)

/* A player gets everything up to the last flush, and so does a card that is
 * pulled out up to the last sync */
#define FLUSH_NS (1 * NS_PER_SEC)
#define SYNC_NS (2 * NS_PER_SEC)

#define STEP_MS 40

struct picture {
	struct picture *next;
	int64_t at;
	size_t len;
	bool key;
	uint8_t data[];
};

struct writer {
	struct writer_config cfg;
	char path[4096];
	pthread_t thread;
	bool threaded;

	pthread_mutex_t lock;	/* the queue, the state and what is asked for */
	pthread_cond_t wake;
	struct picture *head, *tail;
	size_t queued;
	enum writer_state state;
	bool want_key, last;
	uint8_t sets[512];
	size_t sets_len;

	/* The writer's own from here on */
	AVFormatContext *mux;
	AVCodecContext *flac;
	AVFrame *frame;
	AVPacket *pkt;
	int fd, file;
	int error;		/* errno of the first write that failed */
	int64_t base;		/* the recording's sample at which this file starts */
	int64_t bytes;		/* in the files before this one */
	int64_t whole;		/* this file up to its last flush */
	int64_t flushed, synced;	/* when */
	int64_t pictures;
};

static void fail(struct writer *w, enum writer_state state, const char *what, int averr)
{
	char why[128];
	enum writer_state was;

	if (w->error == ENOSPC)
		state = WRITER_FULL;
	pthread_mutex_lock(&w->lock);
	was = w->state;
	if (was != WRITER_FAILED)
		w->state = state;
	pthread_mutex_unlock(&w->lock);
	if (was != WRITER_OK || state == WRITER_FULL)
		return;
	if (w->error)
		note("%s: %s", what, strerror(w->error));
	else
		note("%s: %s", what, averr ? av_make_error_string(why, sizeof(why), averr) : "failed");
}

static int file_write(void *opaque, const uint8_t *buf, int size)
{
	struct writer *w = opaque;
	int done = 0;

	while (done < size) {
		ssize_t n = write(w->fd, buf + done, (size_t)(size - done));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (!w->error)
				w->error = n ? errno : EIO;
			return AVERROR(w->error);
		}
		done += (int)n;
	}
	return size;
}

static int64_t file_seek(void *opaque, int64_t offset, int whence)
{
	struct writer *w = opaque;
	off_t at;

	if (whence & AVSEEK_SIZE)
		return AVERROR(ENOSYS);
	at = lseek(w->fd, offset, whence);
	return at < 0 ? AVERROR(errno) : at;
}

/* Never writes over anything: a name that is taken gets skipped, but the first */
static bool file_open(struct writer *w)
{
	char tail[24];

	do {
		w->file++;
		snprintf(tail, sizeof(tail), "-%d", w->file);
		if (!name_with(w->path, sizeof(w->path), w->cfg.path, w->file > 1 ? tail : "",
			       ".mkv")) {
			note("%s: the name has to end in .mkv", w->cfg.path);
			return false;
		}
		w->fd = open(w->path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	} while (w->fd < 0 && errno == EEXIST && w->file > 1 && w->file < 999);
	if (w->fd < 0) {
		note("%s: %s", w->path, strerror(errno));
		return false;
	}
	/* "leaf-recorder --finish" keeps its hands off a file that is locked */
	flock(w->fd, LOCK_EX | LOCK_NB);
	return true;
}

struct writer *writer_new(const struct writer_config *cfg)
{
	struct writer *w = calloc(1, sizeof(*w));
	pthread_condattr_t attr;

	if (!w)
		return NULL;
	w->cfg = *cfg;
	if (!w->cfg.file_limit)
		w->cfg.file_limit = FILE_LIMIT;
	if (!w->cfg.reserve)
		w->cfg.reserve = RESERVE;
	pthread_mutex_init(&w->lock, NULL);
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&w->wake, &attr);
	w->frame = av_frame_alloc();
	w->pkt = av_packet_alloc();
	if (!w->frame || !w->pkt || !file_open(w)) {
		av_frame_free(&w->frame);
		av_packet_free(&w->pkt);
		free(w);
		return NULL;
	}
	return w;
}

bool writer_no_room(const char *path, int64_t reserve)
{
	int64_t room = room_at(path);

	return room >= 0 && room < (reserve ? reserve : RESERVE) + (16 << 20);
}

bool writer_put(struct writer *w, uint8_t *data, size_t len, bool key, int64_t at)
{
	uint8_t sets[sizeof(w->sets)];
	size_t sets_len;
	struct picture *p;

	len = h264_split(data, len, sets, sizeof(sets), &sets_len);
	if (!len)
		return true;
	p = malloc(sizeof(*p) + len);
	if (!p)
		return false;
	p->next = NULL;
	p->at = at;
	p->len = len;
	p->key = key;
	memcpy(p->data, data, len);
	pthread_mutex_lock(&w->lock);
	if (w->queued + len > QUEUE_MOST) {
		pthread_mutex_unlock(&w->lock);
		free(p);
		return false;
	}
	if (sets_len && !w->sets_len) {
		memcpy(w->sets, sets, sets_len);
		w->sets_len = sets_len;
	}
	if (w->tail)
		w->tail->next = p;
	else
		w->head = p;
	w->tail = p;
	w->queued += len;
	pthread_mutex_unlock(&w->lock);
	return true;
}

bool writer_behind(struct writer *w)
{
	bool behind;

	pthread_mutex_lock(&w->lock);
	behind = w->queued > QUEUE_BEHIND;
	pthread_mutex_unlock(&w->lock);
	return behind;
}

bool writer_wants_key(struct writer *w)
{
	bool want;

	pthread_mutex_lock(&w->lock);
	want = w->want_key;
	w->want_key = false;
	pthread_mutex_unlock(&w->lock);
	return want;
}

enum writer_state writer_state(struct writer *w)
{
	enum writer_state s;

	pthread_mutex_lock(&w->lock);
	s = w->state;
	pthread_mutex_unlock(&w->lock);
	return s;
}

/* ---- One file ---- */

/* The encoder says nothing about its colours. The picture's own header has to,
 * or a player guesses. */
static int name_colours(AVCodecParameters *par)
{
	const AVBitStreamFilter *f = av_bsf_get_by_name("h264_metadata");
	AVBSFContext *bsf;
	int r;

	par->color_range = AVCOL_RANGE_MPEG;
	par->color_primaries = AVCOL_PRI_BT709;
	par->color_trc = AVCOL_TRC_BT709;
	par->color_space = AVCOL_SPC_BT709;
	par->chroma_location = AVCHROMA_LOC_LEFT;
	if (!f || (r = av_bsf_alloc(f, &bsf)) < 0)
		return AVERROR_BSF_NOT_FOUND;
	r = avcodec_parameters_copy(bsf->par_in, par);
	av_opt_set_int(bsf->priv_data, "video_full_range_flag", 0, 0);
	av_opt_set_int(bsf->priv_data, "colour_primaries", AVCOL_PRI_BT709, 0);
	av_opt_set_int(bsf->priv_data, "transfer_characteristics", AVCOL_TRC_BT709, 0);
	av_opt_set_int(bsf->priv_data, "matrix_coefficients", AVCOL_SPC_BT709, 0);
	if (r >= 0)
		r = av_bsf_init(bsf);
	if (r >= 0)
		r = avcodec_parameters_copy(par, bsf->par_out);
	av_bsf_free(&bsf);
	return r;
}

static int add_picture_stream(struct writer *w)
{
	AVStream *st = avformat_new_stream(w->mux, NULL);
	AVCodecParameters *par;

	if (!st)
		return AVERROR(ENOMEM);
	par = st->codecpar;
	par->codec_type = AVMEDIA_TYPE_VIDEO;
	par->codec_id = AV_CODEC_ID_H264;
	par->format = AV_PIX_FMT_NV12;
	par->width = w->cfg.width;
	par->height = w->cfg.height;
	par->sample_aspect_ratio = st->sample_aspect_ratio = (AVRational){ 1, 1 };
	st->avg_frame_rate = av_d2q(w->cfg.fps, 100000);
	pthread_mutex_lock(&w->lock);
	par->extradata = av_mallocz(w->sets_len + AV_INPUT_BUFFER_PADDING_SIZE);
	if (par->extradata) {
		memcpy(par->extradata, w->sets, w->sets_len);
		par->extradata_size = (int)w->sets_len;
	}
	pthread_mutex_unlock(&w->lock);
	if (!par->extradata_size)
		return AVERROR_INVALIDDATA;
	return name_colours(par);
}

static int add_sound_stream(struct writer *w)
{
	const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_FLAC);
	AVStream *st = avformat_new_stream(w->mux, NULL);
	int r;

	w->flac = avcodec_alloc_context3(codec);
	if (!st || !w->flac)
		return AVERROR(ENOMEM);
	w->flac->sample_fmt = AV_SAMPLE_FMT_S16;
	w->flac->sample_rate = SOUND_RATE;
	w->flac->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
	w->flac->time_base = (AVRational){ 1, SOUND_RATE };
	/* Level 5 makes files 2% smaller for twice the work */
	w->flac->compression_level = 2;
	w->flac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	r = avcodec_open2(w->flac, codec, NULL);
	if (r >= 0)
		r = avcodec_parameters_from_context(st->codecpar, w->flac);
	st->time_base = w->flac->time_base;
	if (r < 0)
		return r;
	av_frame_unref(w->frame);
	w->frame->format = w->flac->sample_fmt;
	w->frame->sample_rate = SOUND_RATE;
	w->frame->nb_samples = w->flac->frame_size;
	av_channel_layout_copy(&w->frame->ch_layout, &w->flac->ch_layout);
	r = av_frame_get_buffer(w->frame, 0);
	w->frame->nb_samples = 0;
	w->frame->pts = 0;
	return r;
}

static int file_begin(struct writer *w, int64_t at)
{
	uint8_t *buf = av_malloc(1 << 17);
	char date[32];
	time_t t = time(NULL);
	struct tm tm;
	int r;

	w->base = at;
	w->whole = 0;
	r = avformat_alloc_output_context2(&w->mux, NULL, "matroska", NULL);
	if (r < 0 || !buf) {
		av_free(buf);
		return r < 0 ? r : AVERROR(ENOMEM);
	}
	w->mux->pb = avio_alloc_context(buf, 1 << 17, 1, w, NULL, file_write, file_seek);
	if (!w->mux->pb) {
		av_free(buf);
		return AVERROR(ENOMEM);
	}
	w->mux->flags |= AVFMT_FLAG_CUSTOM_IO;
	gmtime_r(&t, &tm);
	strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", &tm);
	av_dict_set(&w->mux->metadata, "creation_time", date, 0);
	r = add_picture_stream(w);
	if (r >= 0)
		r = add_sound_stream(w);
	if (r >= 0)
		r = avformat_write_header(w->mux, NULL);
	return r < 0 ? r : 0;
}

/* Sends the sound frame, which may be a short one at the end; end: and the rest */
static int sound_send(struct writer *w, bool end)
{
	AVFrame *f = w->frame;
	int r = 0;

	if (f->nb_samples) {
		r = avcodec_send_frame(w->flac, f);
		f->pts += f->nb_samples;
		f->nb_samples = 0;
	}
	if (r >= 0 && end)
		r = avcodec_send_frame(w->flac, NULL);
	while (r >= 0) {
		r = avcodec_receive_packet(w->flac, w->pkt);
		if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
			return 0;
		if (r < 0)
			break;
		w->pkt->stream_index = 1;
		av_packet_rescale_ts(w->pkt, w->flac->time_base, w->mux->streams[1]->time_base);
		r = av_interleaved_write_frame(w->mux, w->pkt);
	}
	return r;
}

/* The sound up to a sample of the recording */
static int sound_until(struct writer *w, int64_t until)
{
	AVFrame *f = w->frame;
	int n, r = 0;

	while (r >= 0) {
		/* The encoder may still hold the buffer of the frame before */
		int had = f->nb_samples;

		f->nb_samples = w->flac->frame_size;
		r = av_frame_make_writable(f);
		f->nb_samples = had;
		if (r < 0)
			break;
		n = timeline_take(w->cfg.sound, until, (int16_t *)(void *)f->data[0] + 2 * had,
				  w->flac->frame_size - had);
		if (!n)
			break;
		f->nb_samples += n;
		if (f->nb_samples == w->flac->frame_size)
			r = sound_send(w, false);
	}
	return r;
}

static int picture_write(struct writer *w, struct picture *p)
{
	AVStream *st = w->mux->streams[0];
	int r = av_new_packet(w->pkt, (int)p->len);

	if (r < 0)
		return r;
	memcpy(w->pkt->data, p->data, p->len);
	w->pkt->stream_index = 0;
	w->pkt->pts = w->pkt->dts = av_rescale_q(p->at - w->base, (AVRational){ 1, SOUND_RATE },
						 st->time_base);
	w->pkt->duration = av_rescale_q(1, av_inv_q(st->avg_frame_rate), st->time_base);
	if (p->key)
		w->pkt->flags |= AV_PKT_FLAG_KEY;
	w->pictures++;
	return av_interleaved_write_frame(w->mux, w->pkt);
}

static int file_flush(struct writer *w, int64_t now)
{
	int r = av_write_frame(w->mux, NULL);

	avio_flush(w->mux->pb);
	if (w->mux->pb->error)
		r = w->mux->pb->error;
	if (r < 0)
		return r;
	w->whole = avio_tell(w->mux->pb);
	w->flushed = now;
	if (now - w->synced >= SYNC_NS) {
		if (sync_file(w->fd)) {
			w->error = errno;
			return AVERROR(errno);
		}
		w->synced = now;
	}
	return 0;
}

/* The end of a file. After a write that failed it ends at its last whole flush. */
static bool file_end(struct writer *w)
{
	int r = 0;

	if (w->mux && !w->error && writer_state(w) != WRITER_FAILED) {
		r = sound_send(w, true);
		if (r >= 0)
			r = av_write_trailer(w->mux);
		avio_flush(w->mux->pb);
		if (r >= 0)
			r = w->mux->pb->error;
		if (r >= 0)
			w->whole = avio_size(w->mux->pb);
	}
	if (w->error || r < 0) {
		fail(w, WRITER_FAILED, w->path, r);
		if (ftruncate(w->fd, w->whole))
			note("%s: %s", w->path, strerror(errno));
	}
	if (sync_file(w->fd) && !w->error) {
		w->error = errno;
		fail(w, WRITER_FAILED, w->path, 0);
	}
	sync_folder_of(w->path);
	/* No picture ever came */
	if (!w->whole)
		unlink(w->path);
	w->bytes += w->whole;
	w->whole = 0;
	close(w->fd);
	w->fd = -1;
	if (w->mux) {
		if (w->mux->pb) {
			av_freep(&w->mux->pb->buffer);
			avio_context_free(&w->mux->pb);
		}
		avformat_free_context(w->mux);
		w->mux = NULL;
	}
	avcodec_free_context(&w->flac);
	return writer_state(w) != WRITER_FAILED;
}

static struct picture *next_picture(struct writer *w, int64_t until)
{
	struct picture *p;

	pthread_mutex_lock(&w->lock);
	p = w->head && w->head->at < until ? w->head : NULL;
	if (p) {
		w->head = p->next;
		if (!w->head)
			w->tail = NULL;
		w->queued -= p->len;
	}
	pthread_mutex_unlock(&w->lock);
	return p;
}

static int write_due(struct writer *w, int64_t until)
{
	struct picture *p;
	int r = 0;

	while (r >= 0 && (p = next_picture(w, until))) {
		if (w->mux) {
			r = sound_until(w, p->at);
			if (r >= 0 && p->key && avio_tell(w->mux->pb) >= w->cfg.file_limit) {
				if (!file_end(w) || !file_open(w)) {
					free(p);
					return AVERROR_EXTERNAL;
				}
				say("file %s", w->path);
			}
		}
		if (r >= 0 && !w->mux && p->key)
			r = file_begin(w, p->at);
		if (r >= 0 && w->mux)
			r = picture_write(w, p);
		free(p);
	}
	if (r >= 0 && w->mux)
		r = sound_until(w, until);
	return r;
}

void writer_step(struct writer *w, int64_t now)
{
	int64_t room;
	int r;

	timeline_run(w->cfg.sound, now);
	if (w->fd < 0 || w->error || writer_state(w) == WRITER_FAILED)
		return;
	r = write_due(w, clock_before(w->cfg.clock, ns_to_samples(now - WRITER_LAG_NS)));
	if (r >= 0 && w->mux && now - w->flushed >= FLUSH_NS) {
		r = file_flush(w, now);
		room = room_at(w->path);
		if (room >= 0 && room < w->bytes + w->whole + w->cfg.reserve)
			fail(w, WRITER_FULL, w->path, 0);
		if (w->whole >= w->cfg.file_limit) {
			pthread_mutex_lock(&w->lock);
			w->want_key = true;
			pthread_mutex_unlock(&w->lock);
		}
	}
	if (r < 0)
		fail(w, WRITER_FAILED, w->path, r);
}

static bool all_written(struct writer *w)
{
	bool last;

	pthread_mutex_lock(&w->lock);
	last = w->last && (!w->head || w->state == WRITER_FAILED || w->error);
	pthread_mutex_unlock(&w->lock);
	return last;
}

static void *writer_thread(void *arg)
{
	struct writer *w = arg;
	int64_t now, until;
	struct timespec t;

	/* WRITER_LAG_NS and the queue give it all the time it needs */
	stand_back();
	for (;;) {
		now = now_ns();
		writer_step(w, now);
		if (all_written(w) &&
		    clock_before(w->cfg.clock, ns_to_samples(now - WRITER_LAG_NS)) >=
			    clock_length(w->cfg.clock))
			return NULL;
		until = now_ns() + STEP_MS * NS_PER_MS;
		t.tv_sec = until / NS_PER_SEC;
		t.tv_nsec = until % NS_PER_SEC;
		pthread_mutex_lock(&w->lock);
		pthread_cond_timedwait(&w->wake, &w->lock, &t);
		pthread_mutex_unlock(&w->lock);
	}
}

bool writer_start(struct writer *w)
{
	w->threaded = !pthread_create(&w->thread, NULL, writer_thread, w);
	return w->threaded;
}

bool writer_finish(struct writer *w, struct writer_result *result)
{
	struct picture *p;
	bool good = true;

	pthread_mutex_lock(&w->lock);
	w->last = true;
	pthread_mutex_unlock(&w->lock);
	if (w->threaded)
		pthread_join(w->thread, NULL);
	else
		writer_step(w, INT64_MAX / 2);
	if (w->fd >= 0)
		good = file_end(w);
	else
		good = false;
	if (result)
		*result = (struct writer_result){
			.files = w->file,
			.bytes = w->bytes,
			.pictures = w->pictures,
			.samples = timeline_taken(w->cfg.sound),
		};
	while ((p = w->head)) {
		w->head = p->next;
		free(p);
	}
	av_frame_free(&w->frame);
	av_packet_free(&w->pkt);
	free(w);
	return good;
}
