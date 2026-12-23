/* SPDX-License-Identifier: MIT */
#ifndef LR_UTIL_H
#define LR_UTIL_H

#include <stdbool.h>
#include <stdint.h>

#define NS_PER_SEC 1000000000LL
#define NS_PER_MS 1000000LL
#define SOUND_RATE 48000

/* CLOCK_MONOTONIC: the clock of the kernel's vblank times too. It stands still
 * while the unit sleeps, so a sleep leaves no hole in a recording. */
int64_t now_ns(void);

/* This thread can wait: the game's go first. Only for the thread that calls it. */
void stand_back(void);

/* One line on stderr, "leaf-recorder: ..." */
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* One line on stdout, flushed: what a frontend reads (README, "What it prints") */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* From here on only say() writes to stdout; what libraries print there goes to stderr */
bool say_alone(void);

#endif
