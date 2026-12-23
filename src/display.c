/* SPDX-License-Identifier: MIT */
#include "display.h"

#include <stdio.h>
#include <string.h>

/* KEY=VALUE, the value bare or in double quotes */
static bool key_value(const char *line, const char *key, char *out, size_t size)
{
	size_t n = strlen(key), len;

	if (strncmp(line, key, n) || line[n] != '=')
		return false;
	line += n + 1;
	if (*line == '"')
		line++;
	len = strcspn(line, "\"\r\n");
	if (len >= size)
		return false;
	memcpy(out, line, len);
	out[len] = '\0';
	return true;
}

void board_read(const char *path, struct board *b)
{
	char line[256];
	FILE *f = fopen(path, "r");

	memset(b, 0, sizeof(*b));
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		key_value(line, "XYLEM_TOP_CONNECTOR", b->panel, sizeof(b->panel));
		key_value(line, "XYLEM_HDMI_CONNECTOR", b->hdmi, sizeof(b->hdmi));
	}
	fclose(f);
}

bool tv_alone(const char *path)
{
	char word[16] = "";
	FILE *f = fopen(path, "r");

	if (!f)
		return false;
	if (fscanf(f, "%15s", word) != 1)
		word[0] = '\0';
	fclose(f);
	return !strcmp(word, "tv");
}

static bool is_hdmi(const struct head *h, const struct board *b)
{
	return b->hdmi[0] ? !strcmp(h->name, b->hdmi) : !strncmp(h->name, "HDMI", 4);
}

static bool is_panel(const struct head *h, const struct board *b)
{
	return b->panel[0] ? !strcmp(h->name, b->panel) : !is_hdmi(h, b);
}

int head_pick(const struct head *h, int n, const struct board *b, bool tv)
{
	int i, other = -1;

	for (i = 0; i < n; i++) {
		if (!h[i].crtc || !h[i].lit)
			continue;
		if (tv ? is_hdmi(&h[i], b) : is_panel(&h[i], b))
			return i;
		if (is_hdmi(&h[i], b) || is_panel(&h[i], b))
			other = i;
	}
	return other;
}

struct view view_of(int src_w, int src_h, int out_w, int out_h)
{
	struct view v = { .turned = src_h > src_w, .w = 1, .h = 1 };
	int w = v.turned ? src_h : src_w, h = v.turned ? src_w : src_h;

	if (w >= out_w && h >= out_h) {
		v.w = (float)out_w / w;
		v.h = (float)out_h / h;
		v.x = (float)((w - out_w) / 2) / w;
		v.y = (float)((h - out_h) / 2) / h;
	}
	return v;
}

int refresh_step(double hz)
{
	int step = 1;

	while (hz / step > 66)
		step++;
	return step;
}
