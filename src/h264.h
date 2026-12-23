/* SPDX-License-Identifier: MIT */
/* The little of H.264 the recorder has to know: where the NAL units of the
 * encoder's output begin, and which of them are parameter sets. */
#ifndef LR_H264_H
#define LR_H264_H

#include <stddef.h>
#include <stdint.h>

/*
 * Splits one encoded picture (Annex B) in place. The parameter sets (SPS, PPS)
 * go to sets, each with its start code, and *sets_len says how much; the picture
 * itself is moved to the front of data. Returns the picture's length. Parameter
 * sets that don't fit in sets_size are dropped, and *sets_len is then 0.
 *
 * The file has them once, in its header. The encoder repeats them before every
 * key frame, where a player doesn't need them and MP4 doesn't want them.
 */
size_t h264_split(uint8_t *data, size_t len, uint8_t *sets, size_t sets_size, size_t *sets_len);

#endif
