/* SPDX-License-Identifier: MIT */
/*
 * The chip's H.264 encoder, through V4L2 ("rkvenc", from xylem's kernel).
 *
 * It reads its pictures from dma-buf memory the GPU drew them in, so the CPU
 * never touches a pixel. FFmpeg's h264_v4l2m2m would copy every one, and it
 * can't write Matroska: it has no header before the first picture is encoded.
 */
#ifndef LR_ENCODER_H
#define LR_ENCODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One is drawn, one encoded, and two are spare for a moment of delay */
#define PICTURES 4

struct encoder;

struct encoder_config {
	int width, height;
	double fps;
	int bitrate;	/* bits a second */
	int group;	/* a key frame every so many pictures */
	int finest;	/* the lowest QP: a picture that is easy needn't be perfect */
};

/* One encoded picture, in memory that may be written to */
typedef bool (*encoder_sink)(void *to, uint8_t *data, size_t len, bool key, int64_t at);

/* NULL: *missing says whether the encoder isn't there at all. Else it said why. */
struct encoder *encoder_open(const struct encoder_config *cfg, bool *missing);

/* The dma-buf of an NV12 picture, its rows without a gap, Y then CbCr */
int encoder_picture(const struct encoder *e, int i);

/* A picture that may be drawn; -1: all are in use */
int encoder_spare(const struct encoder *e);

/* at comes back with the encoded picture; key: make it a key frame */
bool encoder_send(struct encoder *e, int i, int64_t at, bool key);

/* Hands over what is done. False when the sink said so or the encoder is stuck. */
bool encoder_collect(struct encoder *e, encoder_sink sink, void *to);

/* Waits until it has nothing left to do */
bool encoder_drain(struct encoder *e, encoder_sink sink, void *to);

void encoder_close(struct encoder *e);

#endif
