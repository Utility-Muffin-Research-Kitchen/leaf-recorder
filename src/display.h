/* SPDX-License-Identifier: MIT */
/* Which screen to record, and which part of it. No DRM and no GPU in here. */
#ifndef LR_DISPLAY_H
#define LR_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#define BOARD_FILE "/etc/xylem/board"
#define HDMI_ACTIVE_FILE "/run/xylem/display/hdmi-active"

struct board {
	char panel[32];	/* XYLEM_TOP_CONNECTOR: the panel games are on */
	char hdmi[32];	/* XYLEM_HDMI_CONNECTOR; empty: the board has no HDMI port */
};

/* Both fields are empty when the file or the key isn't there */
void board_read(const char *path, struct board *b);

/* True while the TV is on alone: the file's first word is "tv" */
bool tv_alone(const char *path);

struct head {
	char name[32];	/* "DSI-1" */
	uint32_t crtc;	/* 0: off */
	bool lit;	/* its CRTC shows a buffer */
};

/* The head to record: the TV when it is on alone, else the panel. When that one
 * shows nothing, one that does: a cable was just moved, and the file and the
 * screens change at different moments. -1: every screen is dark. */
int head_pick(const struct head *h, int n, const struct board *b, bool tv);

/* Where a picture of out_w x out_h lies in a buffer of src_w x src_h. A buffer
 * that is higher than wide is a portrait panel, held with its top to the right;
 * its size is given here as the player sees it. A larger screen (a TV) has the
 * picture in its middle, pixel for pixel. A smaller one is stretched. */
struct view {
	bool turned;
	float x, y;	/* the picture's corner in the buffer, as seen: 0 to 1 */
	float w, h;	/* and its size */
};
struct view view_of(int src_w, int src_h, int out_w, int out_h);

/* Take every how many-th refresh: 60 frames a second at most, evenly spaced */
int refresh_step(double hz);

#endif
