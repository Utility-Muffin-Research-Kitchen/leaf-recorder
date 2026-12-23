/* SPDX-License-Identifier: MIT */
#include "h264.h"

#include <string.h>

enum { NAL_SPS = 7, NAL_PPS = 8, NAL_AUD = 9 };

/* The next start code at or after p, 00 00 01, or end */
static uint8_t *start_code(uint8_t *p, uint8_t *end)
{
	for (; p + 3 <= end; p++) {
		p = memchr(p, 0, (size_t)(end - p));
		if (!p || p + 3 > end)
			return end;
		if (!p[1] && p[2] == 1)
			return p;
	}
	return end;
}

size_t h264_split(uint8_t *data, size_t len, uint8_t *sets, size_t sets_size, size_t *sets_len)
{
	uint8_t *end = data + len, *at = start_code(data, end), *out = data;
	size_t used = 0, n;
	int type, fits = 1;

	while (at < end) {
		uint8_t *nal = at + 3, *next = start_code(nal, end), *stop = next;

		/* A start code may have one more zero in front, which isn't the
		 * unit's before it */
		while (stop > nal && next < end && stop[-1] == 0)
			stop--;
		n = (size_t)(stop - nal);
		type = n ? nal[0] & 31 : NAL_AUD;
		if (type == NAL_SPS || type == NAL_PPS) {
			if (used + n + 4 <= sets_size) {
				memcpy(sets + used, "\0\0\0\1", 4);
				memcpy(sets + used + 4, nal, n);
				used += n + 4;
			} else {
				fits = 0;
			}
		} else if (type != NAL_AUD) {
			/* Never past at: what is written is at most what was read */
			memmove(out + 3, nal, n);
			memcpy(out, "\0\0\1", 3);
			out += 3 + n;
		}
		at = next;
	}
	*sets_len = fits ? used : 0;
	return (size_t)(out - data);
}
