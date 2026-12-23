/* SPDX-License-Identifier: MIT */
#include "encoder.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "util.h"

#define DRIVER "rkvenc"
#define OUTPUTS 4

/* An encoder that takes this long for a picture is stuck: it needs 5 ms */
#define STUCK_NS (3 * NS_PER_SEC)

#define PICTURE_QUEUE V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define STREAM_QUEUE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

struct encoder {
	struct encoder_config cfg;
	int fd;
	int picture[PICTURES];
	size_t picture_size;
	bool busy[PICTURES];
	int waiting;		/* sent and not back as a stream yet */
	int64_t since;		/* when the encoder last showed a sign of life */
	uint8_t *out[OUTPUTS];
	size_t out_size[OUTPUTS];
	uint8_t *copy;		/* the outputs are uncached memory */
	size_t copy_size;
	int errors;
	bool broken;		/* a picture is missing: the next ones need a key frame */
};

static int ask(int fd, unsigned long what, void *arg)
{
	int r;

	do
		r = ioctl(fd, what, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

static int find_device(void)
{
	char name[32];

	for (int i = 0; i < 64; i++) {
		struct v4l2_capability cap = { 0 };
		int fd;

		snprintf(name, sizeof(name), "/dev/video%d", i);
		fd = open(name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!ask(fd, VIDIOC_QUERYCAP, &cap) && !strcmp((char *)cap.driver, DRIVER))
			return fd;
		close(fd);
	}
	return -1;
}

static bool set(struct encoder *e, uint32_t id, int value, const char *name)
{
	struct v4l2_ext_control c = { .id = id, .value = value };
	struct v4l2_ext_controls all = {
		.which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &c,
	};

	if (!ask(e->fd, VIDIOC_S_EXT_CTRLS, &all))
		return true;
	note("encoder: %s %d: %s", name, value, strerror(errno));
	return false;
}

static bool set_format(struct encoder *e, uint32_t type, uint32_t pixels)
{
	struct v4l2_format f = { .type = type };
	struct v4l2_pix_format_mplane *p = &f.fmt.pix_mp;

	p->width = (uint32_t)e->cfg.width;
	p->height = (uint32_t)e->cfg.height;
	p->pixelformat = pixels;
	p->num_planes = 1;
	if (ask(e->fd, VIDIOC_S_FMT, &f)) {
		note("encoder: %dx%d: %s", e->cfg.width, e->cfg.height, strerror(errno));
		return false;
	}
	if (p->width != (uint32_t)e->cfg.width || p->height != (uint32_t)e->cfg.height ||
	    (type == PICTURE_QUEUE && p->plane_fmt[0].bytesperline != (uint32_t)e->cfg.width)) {
		note("encoder: takes %ux%u with rows of %u bytes, not %dx%d", p->width, p->height,
		     p->plane_fmt[0].bytesperline, e->cfg.width, e->cfg.height);
		return false;
	}
	return true;
}

static bool get_buffers(struct encoder *e, uint32_t type, uint32_t memory, uint32_t count)
{
	struct v4l2_requestbuffers r = { .count = count, .type = type, .memory = memory };

	if (!ask(e->fd, VIDIOC_REQBUFS, &r) && r.count == count)
		return true;
	note("encoder: buffers: %s", strerror(errno));
	return false;
}

static struct v4l2_buffer output(struct v4l2_plane *plane, uint32_t i)
{
	*plane = (struct v4l2_plane){ 0 };
	return (struct v4l2_buffer){
		.type = STREAM_QUEUE, .memory = V4L2_MEMORY_MMAP, .index = i,
		.length = 1, .m.planes = plane,
	};
}

static bool map_outputs(struct encoder *e)
{
	struct v4l2_plane plane;
	struct v4l2_buffer b;

	for (uint32_t i = 0; i < OUTPUTS; i++) {
		b = output(&plane, i);
		if (ask(e->fd, VIDIOC_QUERYBUF, &b))
			return false;
		e->out[i] = mmap(NULL, plane.length, PROT_READ, MAP_SHARED, e->fd,
				 plane.m.mem_offset);
		if (e->out[i] == MAP_FAILED) {
			e->out[i] = NULL;
			return false;
		}
		e->out_size[i] = plane.length;
		if (plane.length > e->copy_size)
			e->copy_size = plane.length;
		b = output(&plane, i);
		if (ask(e->fd, VIDIOC_QBUF, &b))
			return false;
	}
	e->copy = malloc(e->copy_size);
	return e->copy;
}

static bool make_pictures(struct encoder *e)
{
	int heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
	size_t page = (size_t)sysconf(_SC_PAGESIZE);

	e->picture_size = (size_t)e->cfg.width * (size_t)e->cfg.height * 3 / 2;
	for (int i = 0; i < PICTURES && heap >= 0; i++) {
		struct dma_heap_allocation_data d = {
			.len = (e->picture_size + page - 1) & ~(page - 1),
			.fd_flags = O_RDWR | O_CLOEXEC,
		};

		if (ask(heap, DMA_HEAP_IOCTL_ALLOC, &d))
			break;
		e->picture[i] = (int)d.fd;
	}
	if (heap < 0 || e->picture[PICTURES - 1] < 0) {
		note("encoder: memory for the pictures: %s", strerror(errno));
		if (heap >= 0)
			close(heap);
		return false;
	}
	close(heap);
	return true;
}

static bool start(struct encoder *e)
{
	int type = STREAM_QUEUE;

	if (ask(e->fd, VIDIOC_STREAMON, &type))
		return false;
	type = PICTURE_QUEUE;
	return !ask(e->fd, VIDIOC_STREAMON, &type);
}

struct encoder *encoder_open(const struct encoder_config *cfg, bool *missing)
{
	struct v4l2_streamparm rate = { .type = PICTURE_QUEUE };
	struct encoder *e = calloc(1, sizeof(*e));

	*missing = false;
	if (!e)
		return NULL;
	e->cfg = *cfg;
	for (int i = 0; i < PICTURES; i++)
		e->picture[i] = -1;
	e->fd = find_device();
	if (e->fd < 0) {
		*missing = true;
		free(e);
		return NULL;
	}
	rate.parm.output.timeperframe.numerator = 1000;
	rate.parm.output.timeperframe.denominator = (uint32_t)lrint(cfg->fps * 1000);
	if (!set_format(e, STREAM_QUEUE, V4L2_PIX_FMT_H264) ||
	    !set_format(e, PICTURE_QUEUE, V4L2_PIX_FMT_NV12) ||
	    ask(e->fd, VIDIOC_S_PARM, &rate) ||
	    !set(e, V4L2_CID_MPEG_VIDEO_BITRATE, cfg->bitrate, "bit rate") ||
	    !set(e, V4L2_CID_MPEG_VIDEO_GOP_SIZE, cfg->group, "group") ||
	    !set(e, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, cfg->group, "key frame every") ||
	    !set(e, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, cfg->finest, "lowest QP") ||
	    !get_buffers(e, STREAM_QUEUE, V4L2_MEMORY_MMAP, OUTPUTS) ||
	    !get_buffers(e, PICTURE_QUEUE, V4L2_MEMORY_DMABUF, PICTURES) ||
	    !make_pictures(e) || !map_outputs(e) || !start(e)) {
		note("the encoder doesn't start: %s", strerror(errno));
		encoder_close(e);
		return NULL;
	}
	return e;
}

int encoder_picture(const struct encoder *e, int i)
{
	return e->picture[i];
}

int encoder_spare(const struct encoder *e)
{
	for (int i = 0; i < PICTURES; i++)
		if (!e->busy[i])
			return i;
	return -1;
}

bool encoder_send(struct encoder *e, int i, int64_t at, bool key)
{
	struct v4l2_plane plane = {
		.bytesused = (uint32_t)e->picture_size,
		.length = (uint32_t)e->picture_size,
		.m.fd = e->picture[i],
	};
	struct v4l2_buffer b = {
		.type = PICTURE_QUEUE, .memory = V4L2_MEMORY_DMABUF, .index = (uint32_t)i,
		.length = 1, .m.planes = &plane,
		/* The driver only carries it over, so it can be any number */
		.timestamp = { .tv_sec = at / 1000000, .tv_usec = at % 1000000 },
	};

	if (key || e->broken)
		set(e, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1, "key frame");
	if (ask(e->fd, VIDIOC_QBUF, &b)) {
		note("encoder: picture: %s", strerror(errno));
		return false;
	}
	if (!e->waiting++)
		e->since = now_ns();
	e->busy[i] = true;
	e->broken = false;
	return true;
}

static void take_pictures_back(struct encoder *e)
{
	struct v4l2_plane plane;

	for (;;) {
		struct v4l2_buffer b = {
			.type = PICTURE_QUEUE, .memory = V4L2_MEMORY_DMABUF,
			.length = 1, .m.planes = &plane,
		};

		if (ask(e->fd, VIDIOC_DQBUF, &b))
			return;
		if (b.index < PICTURES)
			e->busy[b.index] = false;
	}
}

bool encoder_collect(struct encoder *e, encoder_sink sink, void *to)
{
	struct v4l2_plane plane;
	struct v4l2_buffer b;
	bool good = true;

	take_pictures_back(e);
	while (good) {
		b = output(&plane, 0);
		if (ask(e->fd, VIDIOC_DQBUF, &b)) {
			if (errno != EAGAIN) {
				note("encoder: %s", strerror(errno));
				return false;
			}
			break;
		}
		e->waiting--;
		e->since = now_ns();
		if (b.flags & V4L2_BUF_FLAG_ERROR) {
			/* The driver gives up by itself after several in a row, and
			 * then nothing comes back any more */
			if (!e->errors++)
				note("encoder: a picture failed");
			e->broken = true;
		} else if (plane.bytesused && plane.bytesused <= e->copy_size) {
			memcpy(e->copy, e->out[b.index], plane.bytesused);
			good = sink(to, e->copy, plane.bytesused,
				    b.flags & V4L2_BUF_FLAG_KEYFRAME,
				    (int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec);
		}
		b = output(&plane, b.index);
		if (ask(e->fd, VIDIOC_QBUF, &b)) {
			note("encoder: %s", strerror(errno));
			return false;
		}
	}
	if (good && e->waiting > 0 && now_ns() - e->since > STUCK_NS) {
		note("the encoder doesn't answer any more");
		return false;
	}
	return good;
}

bool encoder_drain(struct encoder *e, encoder_sink sink, void *to)
{
	struct pollfd p = { .fd = e->fd, .events = POLLIN };

	while (encoder_collect(e, sink, to)) {
		if (e->waiting <= 0)
			return true;
		poll(&p, 1, 100);
	}
	return false;
}

void encoder_close(struct encoder *e)
{
	int type = PICTURE_QUEUE;

	if (!e)
		return;
	ask(e->fd, VIDIOC_STREAMOFF, &type);
	type = STREAM_QUEUE;
	ask(e->fd, VIDIOC_STREAMOFF, &type);
	for (int i = 0; i < OUTPUTS; i++)
		if (e->out[i])
			munmap(e->out[i], e->out_size[i]);
	for (int i = 0; i < PICTURES; i++)
		if (e->picture[i] >= 0)
			close(e->picture[i]);
	close(e->fd);
	free(e->copy);
	free(e);
}
