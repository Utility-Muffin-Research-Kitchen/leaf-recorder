/* SPDX-License-Identifier: MIT */
/* The parts that need no screen, no encoder and no files of any size. */
#include <math.h>
#include <string.h>
#include <unistd.h>

#include "clock.h"
#include "display.h"
#include "files.h"
#include "h264.h"
#include "options.h"
#include "test.h"
#include "timeline.h"
#include "writer.h"

int failures;

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	fputs(text, f);
	fclose(f);
}

static void test_board(void)
{
	const char *path = "build/test/board";
	struct board b;

	write_file(path, "# a comment\nXYLEM_BOARD=mlp1\nXYLEM_TOP_CONNECTOR=DSI-1\n"
			 "XYLEM_HDMI_CONNECTOR=\"HDMI-A-1\"\nXYLEM_TOP_CONNECTOR_X=no\n");
	board_read(path, &b);
	CHECK(!strcmp(b.panel, "DSI-1"), "%s", b.panel);
	CHECK(!strcmp(b.hdmi, "HDMI-A-1"), "%s", b.hdmi);
	write_file(path, "XYLEM_TOP_CONNECTOR=DSI-2\r\n");
	board_read(path, &b);
	CHECK(!strcmp(b.panel, "DSI-2") && !b.hdmi[0], "%s %s", b.panel, b.hdmi);
	board_read("build/test/none", &b);
	CHECK(!b.panel[0] && !b.hdmi[0]);
}

static void test_tv(void)
{
	const char *path = "build/test/hdmi-active";

	write_file(path, "off\n");
	CHECK(!tv_alone(path));
	write_file(path, "tv 1280x720@60\n");
	CHECK(tv_alone(path));
	write_file(path, "both 1280x720@60\n");
	CHECK(!tv_alone(path));
	write_file(path, "");
	CHECK(!tv_alone(path));
	unlink(path);
	CHECK(!tv_alone(path));
}

static void test_head(void)
{
	struct board one = { "DSI-1", "HDMI-A-1" }, two = { "DSI-2", "" }, none = { "", "" };
	struct head h[] = { { "HDMI-A-1", 5, true }, { "DSI-1", 7, true } };
	struct head d[] = { { "DSI-1", 5, true }, { "DSI-2", 7, true } };

	CHECK(head_pick(h, 2, &one, false) == 1);
	CHECK(head_pick(h, 2, &one, true) == 0);
	CHECK(head_pick(h, 2, &none, false) == 1);
	CHECK(head_pick(h, 2, &none, true) == 0);
	/* The file already says TV, but only the panel shows something, and back */
	h[0].lit = false;
	CHECK(head_pick(h, 2, &one, true) == 1);
	h[0].lit = true;
	h[1].crtc = 0;
	CHECK(head_pick(h, 2, &one, false) == 0);
	h[0].lit = false;
	CHECK(head_pick(h, 2, &one, false) == -1);
	/* Of two panels, the one games are on, and never the other */
	CHECK(head_pick(d, 2, &two, false) == 1);
	d[1].lit = false;
	CHECK(head_pick(d, 2, &two, false) == -1);
	CHECK(head_pick(NULL, 0, &one, false) == -1);
}

static bool near(double a, double b)
{
	return fabs(a - b) < 1e-5;
}

static void test_view(void)
{
	struct view v = view_of(720, 960, 960, 720);

	CHECK(v.turned && near(v.x, 0) && near(v.y, 0) && near(v.w, 1) && near(v.h, 1));
	v = view_of(960, 720, 960, 720);
	CHECK(!v.turned && near(v.w, 1) && near(v.h, 1));
	v = view_of(1280, 720, 960, 720);
	CHECK(!v.turned && near(v.x, 0.125) && near(v.y, 0) && near(v.w, 0.75) && near(v.h, 1));
	v = view_of(1920, 1080, 960, 720);
	CHECK(near(v.x, 0.25) && near(v.y, 1 / 6.0) && near(v.w, 0.5) && near(v.h, 2 / 3.0));
	/* A 640x480 screen has no 960x720 picture in it: all of it, larger */
	v = view_of(640, 480, 960, 720);
	CHECK(!v.turned && near(v.x, 0) && near(v.w, 1) && near(v.h, 1));
}

static void test_refresh(void)
{
	CHECK(refresh_step(59.98) == 1);
	CHECK(refresh_step(50) == 1);
	CHECK(refresh_step(60.1) == 1);
	CHECK(refresh_step(100) == 2);
	CHECK(refresh_step(120) == 2);
	CHECK(refresh_step(144) == 3);
}

static void test_clock(void)
{
	struct rec_clock c;
	struct stretch s;
	int64_t sec = SOUND_RATE;

	clock_init(&c);
	CHECK(clock_at(&c, 5 * sec) == -1 && clock_length(&c) == 0 && !clock_stretch(&c, 0, &s));
	clock_go(&c, 100 * NS_PER_SEC);
	clock_go(&c, 101 * NS_PER_SEC);	/* it runs already */
	CHECK(clock_at(&c, 99 * sec) == -1);
	CHECK(clock_at(&c, 100 * sec) == 0);
	CHECK(clock_at(&c, 103 * sec) == 3 * sec);
	clock_stop(&c, 105 * NS_PER_SEC);
	clock_stop(&c, 106 * NS_PER_SEC);
	CHECK(clock_length(&c) == 5 * sec);
	CHECK(clock_at(&c, 105 * sec) == -1);
	clock_go(&c, 200 * NS_PER_SEC);
	CHECK(clock_at(&c, 150 * sec) == -1);
	CHECK(clock_at(&c, 201 * sec) == 6 * sec);
	CHECK(clock_at(&c, 104 * sec) == 4 * sec);
	CHECK(clock_before(&c, 90 * sec) == 0);
	CHECK(clock_before(&c, 102 * sec) == 2 * sec);
	CHECK(clock_before(&c, 150 * sec) == 5 * sec);
	CHECK(clock_before(&c, 202 * sec) == 7 * sec);
	/* A stop before the start of a stretch makes an empty one, not a negative one */
	clock_stop(&c, 199 * NS_PER_SEC);
	CHECK(clock_length(&c) == 5 * sec);
	/* Far more of them than it remembers */
	for (int i = 0; i < 50; i++) {
		clock_go(&c, (300 + 2 * i) * NS_PER_SEC);
		clock_stop(&c, (301 + 2 * i) * NS_PER_SEC);
	}
	CHECK(clock_length(&c) == 55 * sec);
	CHECK(clock_before(&c, 1000 * sec) == 55 * sec);
	/* A sleep of 100 s, which only the clock of the system went through */
	clock_go(&c, 1000 * NS_PER_SEC);
	clock_awake(&c, 1003 * NS_PER_SEC);
	CHECK(clock_before(&c, 1002 * sec) == 57 * sec);
	CHECK(clock_before(&c, 1100 * sec) == 58 * sec);
	clock_stop(&c, 1003 * NS_PER_SEC);
	CHECK(clock_before(&c, 1100 * sec) == 58 * sec);
	clock_go(&c, 1100 * NS_PER_SEC);
	CHECK(clock_before(&c, 1101 * sec) == 58 * sec);
	clock_awake(&c, 1101 * NS_PER_SEC);
	CHECK(clock_before(&c, 1101 * sec) == 59 * sec);
	CHECK(clock_at(&c, 398 * sec + 10) == 54 * sec + 10);
}

static void test_h264(void)
{
	uint8_t d[] = { 0, 0, 0, 1, 0x67, 1, 2, 3, 0, 0, 0, 1, 0x68, 4, 5,
			0, 0, 1, 9, 0xf0, 0, 0, 1, 0x65, 7, 8, 9, 0, 0, 3, 1 };
	static const uint8_t want_sets[] = { 0, 0, 0, 1, 0x67, 1, 2, 3, 0, 0, 0, 1, 0x68, 4, 5 };
	static const uint8_t want[] = { 0, 0, 1, 0x65, 7, 8, 9, 0, 0, 3, 1 };
	uint8_t p[] = { 0, 0, 0, 1, 0x41, 1, 2, 0, 0, 1, 0x41, 3, 4 };
	uint8_t sets[64];
	size_t n, k;

	n = h264_split(d, sizeof(d), sets, sizeof(sets), &k);
	CHECK(k == sizeof(want_sets) && !memcmp(sets, want_sets, k), "%zu", k);
	CHECK(n == sizeof(want) && !memcmp(d, want, n), "%zu", n);
	n = h264_split(p, sizeof(p), sets, sizeof(sets), &k);
	CHECK(!k && n == 12 && p[3] == 0x41 && p[9] == 0x41 && p[11] == 4, "%zu %zu", n, k);
	CHECK(!h264_split(p, 0, sets, sizeof(sets), &k) && !k);
	CHECK(!h264_split((uint8_t[]){ 5, 6, 7, 8 }, 4, sets, sizeof(sets), &k) && !k);
	/* Sets that don't fit are left out whole */
	memcpy(d, want_sets, sizeof(want_sets));
	CHECK(!h264_split(d, sizeof(want_sets), sets, 10, &k) && !k);
}

static void test_names(void)
{
	char out[32];

	CHECK(name_with(out, sizeof(out), "a/b.mkv", "", ".mp4") && !strcmp(out, "a/b.mp4"));
	CHECK(name_with(out, sizeof(out), "a.mkv", "-part2", ".mp4") && !strcmp(out, "a-part2.mp4"));
	CHECK(name_with(out, sizeof(out), "x.y.mkv", "-2", ".mkv") && !strcmp(out, "x.y-2.mkv"));
	CHECK(!name_with(out, sizeof(out), "a.mp4", "", ".mp4"));
	CHECK(!name_with(out, sizeof(out), "a/.mkv", "", ".mp4"));
	CHECK(!name_with(out, sizeof(out), ".mkv", "", ".mp4"));
	CHECK(!name_with(out, 8, "a/bcd.mkv", "-2", ".mkv"));
	CHECK(room_at("build/x.mkv") > 0);
	CHECK(room_at("no/such/x.mkv") < 0);
}

static void test_options(void)
{
	struct options o;
	char *plain[] = { "x", "--bitrate", "2.5M", "--pid", "12", "a.mkv", NULL };
	char *bare[] = { "x", "a.mkv", NULL };
	char *parts[] = { "x", "--finish", "--split", "--delete-source", "a.mkv", NULL };
	char *wrong[][4] = {
		{ "x", NULL }, { "x", "a.mp4", NULL }, { "x", "--split", "a.mkv", NULL },
		{ "x", "a.mkv", "b.mkv", NULL }, { "x", "--bitrate=9", "a.mkv", NULL },
		{ "x", "--bitrate=4Mb", "a.mkv", NULL }, { "x", "--pid=0", "a.mkv", NULL },
	};

	CHECK(options_number("4M") == 4000000);
	CHECK(options_number("2.5M") == 2500000);
	CHECK(options_number("800k") == 800000);
	CHECK(options_number("123") == 123);
	CHECK(options_number("4.5.6") == -1);
	CHECK(options_number("-4") == -1);
	CHECK(options_number("") == -1);
	CHECK(options_number("4MM") == -1);
	CHECK(options_number("1e300") == -1);
	CHECK(options_read(&o, 6, plain) && o.what == DO_RECORD && o.bitrate == 2500000 &&
	      o.game == 12 && !strcmp(o.path, "a.mkv"));
	CHECK(options_read(&o, 2, bare) && o.bitrate == 3000000 && !o.game);
	CHECK(options_read(&o, 5, parts) && o.what == DO_FINISH && o.split && o.delete_source &&
	      o.part_limit == 10000000);
	for (size_t i = 0; i < sizeof(wrong) / sizeof(*wrong); i++) {
		int n = 0;

		while (wrong[i][n])
			n++;
		CHECK(!options_read(&o, n, wrong[i]), "%zu", i);
	}
}

/* ---- The sound's place in time ---- */

struct card {
	double rate;		/* samples a second it really plays */
	double start;		/* when its first sample is heard */
	double late;		/* the most a piece comes late, seconds */
	double stall_at, stall;	/* it stands still for a while */
	int freq;		/* a click every so many of a second */
	double behind, more;	/* so far behind its picture it is heard; more each second */
	double swing;		/* a reading can be this much off, both ways */
};

static double behind(const struct card *c, double t)
{
	return c->behind + c->more * t;
}

static double heard(const struct card *c, int64_t sample)
{
	double t = c->start + (double)sample / c->rate;

	return c->stall && t >= c->stall_at ? t + c->stall : t;
}

/* When the picture that belongs to a sample is on the screen */
static double seen(const struct card *c, int64_t sample)
{
	double t = heard(c, sample);

	return t - behind(c, t);
}

/* A click is one loud sample, at each whole 1/freq second of real time */
static int16_t click(const struct card *c, int64_t sample)
{
	double a = seen(c, sample) * c->freq, b = seen(c, sample + 1) * c->freq;

	return floor(a) != floor(b) ? 20000 : 0;
}

/* Plays a card into a timeline from second 0 to end, and gives the recording */
static int16_t *play(struct rec_clock *clock, const struct card *cards, int n, double end,
		     int64_t *length)
{
	struct timeline *tl = timeline_new(clock);
	int16_t *out = calloc((size_t)(end + 2) * SOUND_RATE, 4), piece[2 * 960];
	struct track *track[4];
	int64_t sent[4] = { 0 }, now;
	int got;

	for (int i = 0; i < n; i++)
		track[i] = track_new(tl);
	*length = 0;
	srand(1);
	for (double t = 0; t < end; t += 0.01) {
		now = (int64_t)(t * 1e9);
		for (int i = 0; i < n; i++) {
			if (cards[i].behind && t >= cards[i].start && !((int)(t * 100 + 0.5) % 7))
				track_behind(track[i], now, (int64_t)(1e9 * (behind(&cards[i], t) +
					      cards[i].swing * (2.0 * rand() / RAND_MAX - 1))));
			while (heard(&cards[i], sent[i] + 960) <= t) {
				double at = heard(&cards[i], sent[i] + 960) +
					    cards[i].late * rand() / RAND_MAX;

				for (int k = 0; k < 960; k++)
					piece[2 * k] = piece[2 * k + 1] = click(&cards[i], sent[i] + k);
				track_push(track[i], (int64_t)(at * 1e9), piece, 960);
				sent[i] += 960;
			}
		}
		timeline_run(tl, now);
		while ((got = timeline_take(tl, clock_before(clock, ns_to_samples(now - WRITER_LAG_NS)),
					    out + 2 * *length, 4096)))
			*length += got;
	}
	timeline_free(tl);
	return out;
}

/* How long the recording play() gives is: it starts at second 1 */
static bool as_long(int64_t length, double end)
{
	return fabs((double)length / SOUND_RATE - (end - 1 - (double)WRITER_LAG_NS / NS_PER_SEC)) < 0.05;
}

/* How far the clicks are from the whole parts of a second they belong to, at most,
 * in ms, after the first from seconds */
static double click_error(const int16_t *out, int64_t length, int freq, double from, int *clicks)
{
	double worst = 0;

	*clicks = 0;
	for (int64_t i = (int64_t)(from * SOUND_RATE); i < length; i++) {
		if (out[2 * i] > 6000) {
			double t = (double)i / SOUND_RATE * freq, off = fabs(t - round(t)) / freq * 1000;

			worst = off > worst ? off : worst;
			++*clicks;
			i += 200;
		}
	}
	return worst;
}

static void test_timeline(void)
{
	static const struct {
		const char *what;
		struct card card;
		double worst;	/* ms */
	} cases[] = {
		{ "as it should", { .rate = 48000, .start = 0.2, .freq = 10 }, 0.2 },
		{ "late pieces", { .rate = 48000, .start = 0.2, .late = 0.03, .freq = 10 }, 3 },
		{ "a fast card", { .rate = 48000 * 1.0005, .start = 0.2, .late = 0.01, .freq = 10 }, 3 },
		{ "a slow card", { .rate = 48000 * 0.9995, .start = 0.2, .late = 0.01, .freq = 10 }, 3 },
		{ "starts later", { .rate = 48000, .start = 3.3, .late = 0.01, .freq = 10 }, 2 },
		{ "stands still", { .rate = 48000, .start = 0.2, .late = 0.005, .stall_at = 6, .stall = 0.7, .freq = 10 }, 2 },
		{ "behind", { .rate = 48000, .start = 0.2, .late = 0.01, .freq = 10, .behind = 0.05 }, 2 },
		{ "behind, up and down", { .rate = 48000, .start = 0.2, .late = 0.01, .freq = 10, .behind = 0.05, .swing = 0.02 }, 9 },
		{ "further and further behind", { .rate = 48000, .start = 0.2, .late = 0.01, .freq = 10, .behind = 0.03, .more = 0.002 }, 4 },
		{ "far behind", { .rate = 48000, .start = 0.5, .late = 0.01, .freq = 10, .behind = 0.39 }, 2 },
	};
	struct rec_clock clock;
	int64_t length;
	int16_t *out;
	int clicks;

	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		double error;

		clock_init(&clock);
		clock_go(&clock, NS_PER_SEC);
		out = play(&clock, &cases[i].card, 1, 30, &length);
		error = click_error(out, length, 10, 0, &clicks);
		CHECK(error <= cases[i].worst, "%s: %.2f ms", cases[i].what, error);
		CHECK(clicks >= 250 - (int)((cases[i].card.start + cases[i].card.stall) * 10) &&
		      clicks <= 290, "%s: %d clicks", cases[i].what, clicks);
		CHECK(as_long(length, 30), "%s: %lld",
		      cases[i].what, (long long)length);
		free(out);
	}
}

static void test_mix(void)
{
	/* The second one clicks between the clicks of the first */
	struct card cards[] = { { .rate = 48000, .start = 0.2, .late = 0.01, .freq = 10 }, { .rate = 48000, .start = 2, .late = 0.01, .freq = 20 } };
	struct rec_clock clock;
	int64_t length;
	int16_t *out;
	int clicks;

	clock_init(&clock);
	clock_go(&clock, NS_PER_SEC);
	out = play(&clock, cards, 2, 12, &length);
	CHECK(click_error(out, length, 20, 2, &clicks) <= 2);
	CHECK(clicks >= 160 && clicks <= 176, "%d", clicks);
	free(out);
}

static void test_silence(void)
{
	struct rec_clock clock;
	int64_t length;
	int16_t *out;
	bool quiet = true;

	clock_init(&clock);
	clock_go(&clock, NS_PER_SEC);
	out = play(&clock, NULL, 0, 5, &length);
	for (int64_t i = 0; i < 2 * length; i++)
		quiet &= !out[i];
	CHECK(quiet && as_long(length, 5), "%lld", (long long)length);
	free(out);
}

int main(void)
{
	test_board();
	test_tv();
	test_head();
	test_view();
	test_refresh();
	test_clock();
	test_h264();
	test_names();
	test_options();
	test_timeline();
	test_mix();
	test_silence();
	printf("units: %s\n", failures ? "FAILED" : "all good");
	return failures != 0;
}
