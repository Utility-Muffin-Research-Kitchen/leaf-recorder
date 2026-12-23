/* SPDX-License-Identifier: MIT */
/*
 * Takes the picture the screen shows, straight from the display controller, and
 * has the GPU turn it upright and into the encoder's colours. Weston, Leaf and
 * the game don't notice.
 */
#ifndef LR_SCREEN_H
#define LR_SCREEN_H

#include <stdbool.h>
#include <stdint.h>

struct screen;

/* NULL: it said why */
struct screen *screen_open(void);

/* The size of a recording: the board's own panel, upright, also when a TV is on */
void screen_size(const struct screen *s, int *width, int *height);

/* How many pictures a second screen_wait waits for */
double screen_rate(const struct screen *s);

/* The memory to draw the encoder's pictures in, NV12 */
bool screen_target(struct screen *s, int i, int fd);

/* Waits for the next picture to appear. Returns when that was, CLOCK_MONOTONIC,
 * or -1 when no screen is on; it has waited a moment then as well. */
int64_t screen_wait(struct screen *s);

/* Draws what is on the screen now. False when there is nothing. */
bool screen_draw(struct screen *s, int target);

void screen_close(struct screen *s);

#endif
