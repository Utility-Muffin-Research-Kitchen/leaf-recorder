/* SPDX-License-Identifier: MIT */
/*
 * Whole recordings, made without a handheld: the encoder's part is played by two
 * seconds of what it once made on one (tests/data/flash.h264), over and over, and
 * the game's sound beeps whenever the picture flashes. Then every file is played
 * back, and each beep has to be where its flash is.
 */
#include <errno.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "clock.h"
#include "files.h"
#include "finish.h"
#include "test.h"
#include "timeline.h"
#include "writer.h"

int failures;

/* ---- The encoder's part ---- */

#define PICTURES 120
#define HZ 59.98
static const int flashes[] = { 4, 64 };	/* and the three pictures after each */

static uint8_t *film;
static size_t film_at[PICTURES + 1];

static void read_film(const char *dir)
{
	char path[512];
	size_t len;
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/flash.h264", dir);
	f = fopen(path, "rb");
	if (!f) {
		perror(path);
		exit(1);
	}
	film = malloc(1 << 20);
	len = fread(film, 1, 1 << 20, f);
	fclose(f);
	/* One picture is one unit, and the first has the parameter sets in front */
	for (size_t i = 0; i + 4 < len; i++)
		if (!memcmp(film + i, "\0\0\0\1", 4) && ((film[i + 4] & 31) == 1 || (film[i + 4] & 31) == 5))
			film_at[n++] = i;
	film_at[0] = 0;
	film_at[n] = len;
	if (n != PICTURES) {
		printf("%s: %d pictures\n", path, n);
		exit(1);
	}
}

/* ---- One recording ---- */

struct run {
	const char *path;
	double seconds;			/* until it is stopped */
	double pause[8][2];		/* from, to */
	int64_t file_limit, reserve;
	double kill_at;			/* the program dies on the spot */
	double fill_at;			/* something else fills the card */
	int64_t largest;		/* no file can get larger: a card that fails */
	bool leave_open;		/* ask for the MP4 while it still runs */
	enum writer_state ends;		/* how it ended */
	struct writer_result result;
	bool good;
};

static bool paused(const struct run *r, double t)
{
	for (int i = 0; i < 8; i++)
		if (r->pause[i][1] && t >= r->pause[i][0] && t < r->pause[i][1])
			return true;
	return false;
}

/* Is there a beep at this moment? Flashes come with the pictures, by number. */
static bool beeps(double t)
{
	int n = (int)floor(t * HZ + 1e-6) % PICTURES;

	return (n >= flashes[0] && n < flashes[0] + 4) || (n >= flashes[1] && n < flashes[1] + 4);
}

static void fill_card(const char *path)
{
	char name[512], *block = calloc(1, 4096);
	FILE *f;

	snprintf(name, sizeof(name), "%s.junk", path);
	f = fopen(name, "wb");
	while (f && fwrite(block, 4096, 1, f) == 1 && !fflush(f))
		;
	if (f)
		fclose(f);
	free(block);
}

/* The sound card's clock is not the system's, and pieces are late. Gives the sample
 * it has come to by second t, from the one it was at. */
static int64_t play_until(struct track *track, int64_t sent, double epoch, double t)
{
	const double card_rate = 48000 * 1.0002;

	while ((double)(sent + 960) / card_rate - 0.5 <= t) {
		int16_t piece[2 * 960];

		for (int i = 0; i < 960; i++) {
			double at = (double)(sent + i) / card_rate - 0.5;

			piece[2 * i] = piece[2 * i + 1] = at >= 0 && beeps(at) ?
				(int16_t)(12000 * sin(at * 2 * M_PI * 1000)) : 0;
		}
		track_push(track, (int64_t)((epoch + t + 0.008 * rand() / RAND_MAX) * 1e9), piece, 960);
		sent += 960;
	}
	return sent;
}

/* The film runs on in a pause, as the game does in this test, so that a flash has
 * its place in time and not in the file. A new stretch must begin with a key
 * frame, so pauses end where one is. */
static void record(struct run *r)
{
	struct rec_clock clock;
	struct timeline *sound;
	struct writer *w;
	struct track *track;
	struct writer_config cfg = {
		.path = r->path, .width = 960, .height = 720, .fps = HZ,
		.file_limit = r->file_limit, .reserve = r->reserve ? r->reserve : 1,
		.clock = &clock,
	};
	const double epoch = 1000;
	int64_t sent = 0, next = 0, last = 0;
	bool runs = false;
	double step = 0, t;

	clock_init(&clock);
	sound = timeline_new(&clock);
	cfg.sound = sound;
	w = writer_new(&cfg);
	if (!w) {
		r->good = false;
		timeline_free(sound);
		return;
	}
	track = track_new(sound);
	srand(3);
	for (t = -0.5; t < r->seconds && writer_state(w) == WRITER_OK; t += 0.001) {
		sent = play_until(track, sent, epoch, t);
		while (t >= 0 && (double)next / HZ <= t) {
			int k = (int)(next % PICTURES);
			double at = (double)next / HZ;
			int64_t ns = (int64_t)((epoch + at) * 1e9) + 1000;
			uint8_t copy[65536];
			size_t len = film_at[k + 1] - film_at[k];

			next++;
			if (runs && paused(r, at)) {
				clock_stop(&clock, last + (int64_t)(1e9 / HZ));
				runs = false;
			}
			if (paused(r, at) || (!runs && k))
				continue;
			if (!runs)
				clock_go(&clock, ns);
			runs = true;
			last = ns;
			writer_wants_key(w);
			memcpy(copy, film + film_at[k], len);
			CHECK(writer_put(w, copy, len, !k, clock_at(&clock, ns_to_samples(ns))));
		}
		if (t >= step) {
			writer_step(w, (int64_t)((epoch + t) * 1e9));
			step = t + 0.04;
		}
		if (r->kill_at && t >= r->kill_at)
			kill(getpid(), SIGKILL);
		if (r->fill_at && t >= r->fill_at) {
			fill_card(r->path);
			r->fill_at = 0;
		}
	}
	r->ends = writer_state(w);
	/* The last of the sound is still on its way */
	play_until(track, sent, epoch, t + 0.1);
	if (r->leave_open)
		CHECK(finish(r->path, 0, true) == FINISH_BUSY);
	if (runs)
		clock_stop(&clock, last + (int64_t)(1e9 / HZ));
	r->good = writer_finish(w, &r->result);
	timeline_free(sound);
}

/* ---- Playing it back ---- */

struct seen {
	int pictures, keys, flashes, beeps;
	int64_t samples;
	double length;		/* of the picture */
	double worst;		/* the furthest a beep is from its flash, ms */
	double mean;
	double uneven;		/* the largest step from one picture to the next, ms */
	bool colours, first_key;
	int64_t bytes;
};

static bool look(const char *path, struct seen *s)
{
	AVFormatContext *in = NULL;
	AVCodecContext *dec[2] = { 0 };
	AVFrame *f = av_frame_alloc();
	AVPacket *p = av_packet_alloc();
	double flash[256], beep[256], last = -1, sound = 0, first_sound = -1;
	bool was = false, end = false;
	int64_t quiet = SOUND_RATE;
	struct stat st;

	memset(s, 0, sizeof(*s));
	if (stat(path, &st) || avformat_open_input(&in, path, NULL, NULL) < 0 || in->nb_streams != 2) {
		printf("%s: can't be opened\n", path);
		avformat_close_input(&in);
		av_frame_free(&f);
		av_packet_free(&p);
		return false;
	}
	s->bytes = st.st_size;
	for (int i = 0; i < 2; i++) {
		AVCodecParameters *par = in->streams[i]->codecpar;

		dec[i] = avcodec_alloc_context3(avcodec_find_decoder(par->codec_id));
		avcodec_parameters_to_context(dec[i], par);
		dec[i]->pkt_timebase = in->streams[i]->time_base;
		dec[i]->thread_count = 1;
		if (avcodec_open2(dec[i], NULL, NULL) < 0)
			return false;
		if (!i)
			s->colours = par->color_space == AVCOL_SPC_BT709 && par->color_range == AVCOL_RANGE_MPEG;
	}
	while (!end) {
		end = av_read_frame(in, p) < 0;
		for (int i = 0; i < 2; i++) {
			if (!end && p->stream_index != i)
				continue;
			if (!end && !i) {
				s->keys += !!(p->flags & AV_PKT_FLAG_KEY);
				if (!s->pictures && last < 0 && s->keys)
					s->first_key = true;
			}
			avcodec_send_packet(dec[i], end ? NULL : p);
			while (avcodec_receive_frame(dec[i], f) >= 0) {
				double t = (double)f->pts * av_q2d(in->streams[i]->time_base);

				if (!i) {
					bool on = f->data[0][300 * f->linesize[0] + 300] > 128;

					if (on && !was && s->flashes < 256)
						flash[s->flashes++] = t;
					was = on;
					if (last >= 0 && (t - last) * 1000 > s->uneven)
						s->uneven = (t - last) * 1000;
					/* The picture itself must say it too, not only the file */
					s->colours &= f->colorspace == AVCOL_SPC_BT709;
					last = t;
					s->pictures++;
					continue;
				}
				if (first_sound < 0)
					first_sound = t;
				for (int k = 0; k < f->nb_samples; k++) {
					double v = f->format == AV_SAMPLE_FMT_FLTP ?
						((float *)(void *)f->data[0])[k] :
						((int16_t *)(void *)f->data[0])[2 * k] / 32768.0;

					quiet++;
					if (fabs(v) > 0.05) {
						if (quiet > 4800 && s->beeps < 256)
							beep[s->beeps++] = first_sound + sound / SOUND_RATE;
						quiet = 0;
					}
					sound++;
				}
			}
		}
		av_packet_unref(p);
	}
	s->samples = (int64_t)sound;
	s->length = last + 1 / HZ;
	for (int i = 0; i < s->flashes; i++) {
		double best = 1e9;

		for (int k = 0; k < s->beeps; k++)
			if (fabs(beep[k] - flash[i]) < fabs(best))
				best = beep[k] - flash[i];
		if (fabs(best) * 1000 > s->worst)
			s->worst = fabs(best) * 1000;
		s->mean += best * 1000 / s->flashes;
	}
	avcodec_free_context(&dec[0]);
	avcodec_free_context(&dec[1]);
	avformat_close_input(&in);
	av_frame_free(&f);
	av_packet_free(&p);
	return true;
}

/* All there is to say about a file that should be all right */
static struct seen check(const char *path, double seconds)
{
	struct seen s;

	CHECK(look(path, &s), "%s", path);
	CHECK(fabs(s.length - seconds) < 0.05, "%s: %.3f s of picture, not %.3f", path, s.length, seconds);
	CHECK(fabs((double)s.samples / SOUND_RATE - s.length) < 0.03, "%s: %.3f s of sound, %.3f of picture",
	      path, (double)s.samples / SOUND_RATE, s.length);
	CHECK(s.flashes >= (int)seconds - 1 && s.beeps == s.flashes, "%s: %d flashes, %d beeps", path, s.flashes, s.beeps);
	CHECK(s.worst < 5, "%s: a beep is %.1f ms from its flash", path, s.worst);
	CHECK(s.first_key && s.colours, "%s: key frame first %d, colours %d", path, s.first_key, s.colours);
	return s;
}

static int64_t size_of(const char *path)
{
	struct stat st;

	return stat(path, &st) ? -1 : st.st_size;
}

static int64_t place_of(const char *path, const char *box)
{
	FILE *f = fopen(path, "rb");
	uint8_t h[8];
	int64_t at = 0;

	while (f && !fseek(f, at, SEEK_SET) && fread(h, 8, 1, f) == 1) {
		if (!memcmp(h + 4, box, 4)) {
			fclose(f);
			return at;
		}
		at += (int64_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
	}
	if (f)
		fclose(f);
	return -1;
}

/* Not in the shared folder: Docker on a Mac has no file locks there */
#define DIR "/tmp/rec/"

/* ---- */

static void test_plain(void)
{
	struct run r = { .path = DIR "plain.mkv", .seconds = 20, .leave_open = true };
	struct stat before, after;
	struct seen s;

	record(&r);
	CHECK(r.good && r.ends == WRITER_OK && r.result.files == 1 && r.result.pictures == 1200,
	      "%lld", (long long)r.result.pictures);
	s = check(r.path, 20);
	CHECK(s.pictures == 1200 && s.bytes == r.result.bytes, "%d", s.pictures);
	CHECK(finish(r.path, 0, false) == FINISH_OK);
	s = check(DIR "plain.mp4", 20);
	CHECK(s.pictures == 1200 && s.uneven < 20, "%d pictures, %.1f ms", s.pictures, s.uneven);
	CHECK(place_of(DIR "plain.mp4", "moov") > 0 &&
	      place_of(DIR "plain.mp4", "moov") < place_of(DIR "plain.mp4", "mdat"));
	/* Not made again, and a recording of that name isn't written over */
	stat(DIR "plain.mp4", &before);
	CHECK(finish(r.path, 0, false) == FINISH_OK);
	stat(DIR "plain.mp4", &after);
	CHECK(before.st_ino == after.st_ino);
	record(&r);
	CHECK(!r.good && size_of(r.path) == r.result.bytes);
	CHECK(finish(r.path, 0, true) == FINISH_OK && size_of(r.path) < 0 && size_of(DIR "plain.mp4") > 0);
}

static void test_pause(void)
{
	/* Key frames are every 120 / 59.98 s, so 2.001, 4.001, 6.002 and so on */
	struct run r = { .path = DIR "pause.mkv", .seconds = 20,
			 .pause = { { 3.5, 6 }, { 7.3, 7.9 }, { 11.02, 16 } } };
	double want = 3.5 + (7.3 - 6.002) + (11.02 - 8.003) + (20 - 16.005);
	struct seen s;

	record(&r);
	CHECK(r.good);
	s = check(r.path, want);
	CHECK(finish(r.path, 0, false) == FINISH_OK);
	s = check(DIR "pause.mp4", want);
	CHECK(s.uneven < 20, "%.1f ms", s.uneven);
}

static void test_new_file(void)
{
	struct run r = { .path = DIR "long.mkv", .seconds = 40, .file_limit = 100000 };
	int64_t pictures = 0, samples = 0;
	char name[64];
	struct seen s;

	/* A name that is taken is left alone */
	fclose(fopen(DIR "long-2.mkv", "w"));
	record(&r);
	CHECK(r.good && r.result.files >= 4 && r.result.files < 12, "%d files", r.result.files);
	for (int i = 1; i <= r.result.files; i++) {
		if (i == 2) {
			CHECK(size_of(DIR "long-2.mkv") == 0);
			continue;
		}
		snprintf(name, sizeof(name), i > 1 ? DIR "long-%d.mkv" : DIR "long.mkv", i);
		CHECK(look(name, &s), "%s", name);
		CHECK(s.worst < 5 && s.beeps == s.flashes && s.first_key && s.bytes < 130000,
		      "%s: %.1f ms, %d, %d, %lld", name, s.worst, s.beeps, s.flashes, (long long)s.bytes);
		pictures += s.pictures;
		samples += s.samples;
	}
	CHECK(pictures == 2400 && samples == r.result.samples, "%lld pictures, %lld of %lld samples",
	      (long long)pictures, (long long)samples, (long long)r.result.samples);
	CHECK(finish(DIR "long-3.mkv", 0, false) == FINISH_OK && look(DIR "long-3.mp4", &s) && s.worst < 5);
}

static void test_parts(void)
{
	const int64_t limit = 70000;
	struct run r = { .path = DIR "parts.mkv", .seconds = 30 };
	double length = 0;
	int pictures = 0, n;
	char name[64];
	struct seen s;

	record(&r);
	CHECK(finish(r.path, limit, false) == FINISH_OK);
	for (n = 1;; n++) {
		snprintf(name, sizeof(name), DIR "parts-part%d.mp4", n);
		if (size_of(name) < 0)
			break;
		CHECK(look(name, &s), "%s", name);
		CHECK(s.bytes <= limit && (s.bytes > limit * 2 / 3 || length + s.length > 29.5), "%s: %lld bytes", name, (long long)s.bytes);
		CHECK(s.first_key && s.worst < 5 && s.beeps == s.flashes && s.uneven < 20,
		      "%s: %d, %.1f ms, %d, %d, %.1f ms", name, s.first_key, s.worst, s.beeps, s.flashes, s.uneven);
		CHECK(fabs((double)s.samples / SOUND_RATE - s.length) < 0.03, "%s: %.3f, %.3f", name,
		      (double)s.samples / SOUND_RATE, s.length);
		length += s.length;
		pictures += s.pictures;
	}
	CHECK(n >= 4 && pictures == r.result.pictures && fabs(length - 30) < 0.1, "%d parts, %d pictures, %.2f s",
	      n - 1, pictures, length);
	CHECK(size_of(DIR "parts.mp4") < 0 && size_of(DIR "parts-part1.mp4.part") < 0);
	/* One that is small enough stays one file, under the plain name */
	CHECK(finish(r.path, 10000000, true) == FINISH_OK);
	r = (struct run){ .path = DIR "small.mkv", .seconds = 5 };
	record(&r);
	CHECK(finish(r.path, 10000000, true) == FINISH_OK && size_of(DIR "small.mp4") > 0 &&
	      size_of(DIR "small-part1.mp4") < 0 && size_of(DIR "small.mkv") < 0);
	check(DIR "small.mp4", 5);
}

static void test_killed(void)
{
	struct run r = { .path = DIR "killed.mkv", .seconds = 20, .kill_at = 9.7 };
	int64_t whole;
	struct seen s;
	int status;
	pid_t child;

	fflush(stdout);
	child = fork();
	if (!child) {
		record(&r);
		_exit(0);
	}
	waitpid(child, &status, 0);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
	CHECK(look(r.path, &s) && s.length > 8 && s.length < 9.7 && s.worst < 5 && s.beeps >= s.flashes - 1,
	      "%.2f s, %.1f ms", s.length, s.worst);
	CHECK(finish(r.path, 0, false) == FINISH_OK);
	CHECK(look(DIR "killed.mp4", &s) && s.length > 8 && s.worst < 5 && s.uneven < 20 && s.colours);
	/* The battery came out: the file ends anywhere */
	whole = size_of(r.path);
	for (int64_t cut = whole - 1; cut > whole / 3; cut -= whole / 9 + 7) {
		unlink(DIR "killed.mp4");
		CHECK(!truncate(r.path, cut));
		CHECK(finish(r.path, 0, false) == FINISH_OK, "at %lld", (long long)cut);
		CHECK(look(DIR "killed.mp4", &s) && s.length > 1 && s.first_key, "at %lld", (long long)cut);
	}
	/* Nothing worth keeping */
	CHECK(!truncate(r.path, 300) && !unlink(DIR "killed.mp4"));
	CHECK(finish(r.path, 0, true) == FINISH_FAILED && size_of(r.path) == 300 && size_of(DIR "killed.mp4") < 0 &&
	      size_of(DIR "killed.mp4.part") < 0);
}

/* /small is a file system of 3 MB (see the Makefile) */
static void test_full(void)
{
	struct run r = { .path = "/small/a.mkv", .seconds = 200, .reserve = 2500000 };
	struct seen s;

	if (room_at("/small/x") < 0) {
		printf("no /small, so no test of a full card\n");
		return;
	}
	record(&r);
	CHECK(r.good && r.ends == WRITER_FULL && r.result.pictures < 11000);
	CHECK(look(r.path, &s) && s.pictures == r.result.pictures && s.worst < 5 && s.length > 5, "%.1f s", s.length);
	/* It left room for the MP4 */
	CHECK(finish(r.path, 0, true) == FINISH_OK);
	check("/small/a.mp4", s.length);
	unlink("/small/a.mp4");

	/* Something else takes the last of the room, all at once */
	r = (struct run){ .path = "/small/b.mkv", .seconds = 200, .fill_at = 9 };
	record(&r);
	CHECK(r.ends == WRITER_FULL);
	CHECK(look(r.path, &s) && s.length > 6.5 && s.worst < 5, "%.1f s", s.length);
	CHECK(finish(r.path, 0, true) == FINISH_FAILED && size_of(r.path) > 0 && size_of("/small/b.mp4") < 0 &&
	      size_of("/small/b.mp4.part") < 0);
	unlink("/small/b.mkv.junk");
	CHECK(finish(r.path, 0, true) == FINISH_OK && look("/small/b.mp4", &s) && s.worst < 5);
}

static void test_card_fails(void)
{
	struct run r = { .path = DIR "broken.mkv", .seconds = 60 };
	struct rlimit limit, was;
	struct seen s;

	/* A write that fails for any other reason than a full card */
	signal(SIGXFSZ, SIG_IGN);
	getrlimit(RLIMIT_FSIZE, &was);
	limit = was;
	limit.rlim_cur = 150000;
	setrlimit(RLIMIT_FSIZE, &limit);
	record(&r);
	setrlimit(RLIMIT_FSIZE, &was);
	CHECK(!r.good && r.ends == WRITER_FAILED);
	CHECK(look(r.path, &s) && s.length > 5 && s.worst < 5, "%.1f s", s.length);
	CHECK(finish(r.path, 0, false) == FINISH_OK && look(DIR "broken.mp4", &s) && s.worst < 5);
}

/* A card that can't be read past some point. In front of the C library's own read(). */
static int64_t readable = INT64_MAX;

ssize_t read(int fd, void *buf, size_t size)
{
	if (readable <= 0) {
		errno = EIO;
		return -1;
	}
	if (readable != INT64_MAX) {
		if ((int64_t)size > readable)
			size = (size_t)readable;
		readable -= (int64_t)size;
	}
	return syscall(SYS_read, fd, buf, size);
}

/* Then there is no MP4 of a part of it, and above all the recording stays */
static void test_unreadable(void)
{
	struct run r = { .path = DIR "unreadable.mkv", .seconds = 20 };
	const int64_t limit[] = { 0, 200000 };
	int64_t size;

	record(&r);
	size = size_of(r.path);
	for (int i = 0; i < 2; i++) {
		readable = size / 2;
		CHECK(finish(r.path, limit[i], true) == FINISH_FAILED, "limit %lld", (long long)limit[i]);
		readable = INT64_MAX;
		CHECK(size_of(r.path) == size && size_of(DIR "unreadable.mp4") < 0 &&
		      size_of(DIR "unreadable-part1.mp4") < 0 && size_of(DIR "unreadable.mp4.part") < 0 &&
		      size_of(DIR "unreadable-part1.mp4.part") < 0, "limit %lld", (long long)limit[i]);
	}
	CHECK(finish(r.path, 0, true) == FINISH_OK && size_of(r.path) < 0);
}

static void test_nothing(void)
{
	struct run r = { .path = DIR "nothing.mkv", .seconds = 0 };
	struct run bad = { .path = DIR "no/such/folder.mkv", .seconds = 1 };

	record(&r);
	CHECK(size_of(r.path) < 0);
	record(&bad);
	CHECK(!bad.good);
	CHECK(finish(DIR "nothing.mkv", 0, true) == FINISH_FAILED);
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	av_log_set_level(AV_LOG_FATAL);
	read_film(argv[1]);
	if (system("rm -rf " DIR " && mkdir -p " DIR))
		return 1;
	test_plain();
	test_pause();
	test_new_file();
	test_parts();
	test_killed();
	test_full();
	test_card_fails();
	test_unreadable();
	test_nothing();
	printf("recordings: %s\n", failures ? "FAILED" : "all good");
	return failures != 0;
}
