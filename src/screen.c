/* SPDX-License-Identifier: MIT */
#include "screen.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "display.h"
#include "encoder.h"
#include "util.h"

/* Buffers of the screen that are known to the GPU. Weston has three. */
#define KNOWN 8
/* One that wasn't on the screen for this long is gone: let its memory go */
#define KNOWN_NS (2 * NS_PER_SEC)

/* How often to look whether the picture has moved to another screen */
#define LOOK_NS (NS_PER_SEC / 2)

struct known {
	ino_t id;		/* the dma-buf's inode number: never used twice */
	EGLImageKHR image;
	GLuint texture;
	int64_t used;
};

struct screen {
	int fd;
	struct board board;
	int width, height;
	double hz;		/* of the screen that is on */
	int step;		/* take every how many-th of its refreshes */
	uint32_t crtc;		/* 0: no screen is on */
	int pipe;
	char head[32];
	uint32_t last;		/* the vblank count of the last picture; */
	bool counted;		/* is it known? */
	int64_t looked;
	bool warned;

	struct gbm_device *gbm;
	EGLDisplay egl;
	EGLContext context;
	PFNEGLCREATEIMAGEKHRPROC image_new;
	PFNEGLDESTROYIMAGEKHRPROC image_free;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_texture;
	GLuint program, vertices;
	GLint size, corner, extent, turned;
	GLuint target[PICTURES], target_texture[PICTURES];
	EGLImageKHR target_image[PICTURES];
	struct known known[KNOWN];
};

/* ---- Which screen ---- */

static double mode_hz(const drmModeModeInfo *m)
{
	return m->htotal && m->vtotal ? m->clock * 1000.0 / m->htotal / m->vtotal : 60;
}

/* Weston and the game show one picture on one plane. If there is ever another
 * one on top, it isn't in the recording, so say so. */
static void look_for_planes(struct screen *s)
{
	drmModePlaneRes *all = s->warned ? NULL : drmModeGetPlaneResources(s->fd);
	int shown = 0;

	for (uint32_t i = 0; all && i < all->count_planes; i++) {
		drmModePlane *p = drmModeGetPlane(s->fd, all->planes[i]);

		if (p && p->crtc_id == s->crtc && p->fb_id)
			shown++;
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(all);
	if (shown > 1) {
		note("%s shows %d pictures on top of each other; only one is recorded",
		     s->head, shown);
		s->warned = true;
	}
}

static void look(struct screen *s)
{
	drmModeRes *res = drmModeGetResources(s->fd);
	struct head heads[8];
	double hz[8] = { 0 };
	int n = 0, i;

	s->looked = now_ns();
	for (i = 0; res && i < res->count_connectors && n < 8; i++) {
		drmModeConnector *c = drmModeGetConnectorCurrent(s->fd, res->connectors[i]);
		drmModeEncoder *e = c ? drmModeGetEncoder(s->fd, c->encoder_id) : NULL;
		drmModeCrtc *k = e ? drmModeGetCrtc(s->fd, e->crtc_id) : NULL;
		const char *type = c ? drmModeGetConnectorTypeName(c->connector_type) : NULL;

		if (c) {
			snprintf(heads[n].name, sizeof(heads[n].name), "%s-%u",
				 type ? type : "?", c->connector_type_id);
			heads[n].crtc = k && k->mode_valid ? k->crtc_id : 0;
			heads[n].lit = k && k->buffer_id;
			hz[n] = k ? mode_hz(&k->mode) : 0;
			/* The panel gives the size of a recording */
			if (!s->width && c->count_modes &&
			    (s->board.panel[0] ? !strcmp(heads[n].name, s->board.panel) :
						 c->connector_type == DRM_MODE_CONNECTOR_DSI)) {
				s->width = c->modes[0].hdisplay;
				s->height = c->modes[0].vdisplay;
			}
			n++;
		}
		drmModeFreeCrtc(k);
		drmModeFreeEncoder(e);
		drmModeFreeConnector(c);
	}
	i = head_pick(heads, n, &s->board, tv_alone(HDMI_ACTIVE_FILE));
	if (i < 0) {
		s->crtc = 0;
	} else if (s->crtc != heads[i].crtc || strcmp(s->head, heads[i].name)) {
		s->crtc = heads[i].crtc;
		s->hz = hz[i];
		s->step = refresh_step(s->hz);
		s->counted = false;
		for (s->pipe = 0; s->pipe < res->count_crtcs; s->pipe++)
			if (res->crtcs[s->pipe] == s->crtc)
				break;
		snprintf(s->head, sizeof(s->head), "%s", heads[i].name);
		note("recording %s, %.2f Hz%s", s->head, s->hz,
		     s->step > 1 ? ", not every refresh" : "");
	}
	drmModeFreeResources(res);
	if (s->crtc)
		look_for_planes(s);
}

/* The refresh rate can change while a game runs, with the screen staying on */
static void look_at_rate(struct screen *s, const drmModeCrtc *k)
{
	double hz = mode_hz(&k->mode);

	if (hz > s->hz + 0.5 || hz < s->hz - 0.5) {
		s->hz = hz;
		s->step = refresh_step(hz);
		s->counted = false;
		note("%s went to %.2f Hz", s->head, hz);
	}
}

/* ---- The GPU ---- */

static const char vertex_source[] =
	"#version 300 es\n"
	"void main() {\n"
	"	vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
	"	gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

/*
 * NV12 as one picture of four-byte pixels: a quarter as wide, and half as high
 * again. The upper two thirds are the brightness, the rest the colours. BT.709
 * with 16 to 235, which is what a player takes for a video of this size, and
 * what the file says it is.
 *
 * A colour belongs to the left one of two pixels. The two samples lie on that
 * pixel's edges, so the GPU's own mixing makes 1:2:1 of it and its neighbours.
 */
static const char fragment_source[] =
	"#version 300 es\n"
	"#extension GL_OES_EGL_image_external_essl3 : require\n"
	"precision highp float;\n"
	"uniform samplerExternalOES picture;\n"
	"uniform vec2 size, corner, extent;\n"
	"uniform bool turned;\n"
	"out vec4 four;\n"
	"vec3 at(float x, float y) {\n"
	"	vec2 p = corner + vec2(x, y) / size * extent;\n"
	"	return texture(picture, turned ? vec2(p.y, 1.0 - p.x) : p).rgb;\n"
	"}\n"
	"float bright(float x, float y) {\n"
	"	return dot(at(x, y), vec3(0.18259, 0.61423, 0.06201)) + 0.062745;\n"
	"}\n"
	"vec2 colour(float x, float y) {\n"
	"	vec3 c = (at(x, y) + at(x + 1.0, y)) * 0.5;\n"
	"	return vec2(dot(c, vec3(-0.10064, -0.33857, 0.43922)),\n"
	"		    dot(c, vec3(0.43922, -0.39894, -0.04027))) + 0.501961;\n"
	"}\n"
	"void main() {\n"
	"	float x = floor(gl_FragCoord.x) * 4.0, y = gl_FragCoord.y;\n"
	"	if (y < size.y) {\n"
	"		four = vec4(bright(x + 0.5, y), bright(x + 1.5, y),\n"
	"			    bright(x + 2.5, y), bright(x + 3.5, y));\n"
	"	} else {\n"
	"		y = floor(y - size.y) * 2.0 + 1.0;\n"
	"		four = vec4(colour(x, y), colour(x + 2.0, y));\n"
	"	}\n"
	"}\n";

static GLuint shader(GLenum kind, const char *source)
{
	GLuint s = glCreateShader(kind);
	char log[512] = "";
	GLint ok = 0;

	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (ok)
		return s;
	glGetShaderInfoLog(s, sizeof(log), NULL, log);
	note("shader: %s", log);
	return 0;
}

static bool gpu_open(struct screen *s)
{
	static const EGLint config_wanted[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE,
	};
	static const EGLint plain[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLConfig config;
	EGLint n = 0;
	GLuint v, f;
	GLint ok = 0;

	s->gbm = gbm_create_device(s->fd);
	s->egl = s->gbm ? eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, s->gbm, NULL) : EGL_NO_DISPLAY;
	if (s->egl == EGL_NO_DISPLAY || !eglInitialize(s->egl, NULL, NULL) ||
	    !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(s->egl, config_wanted, &config, 1, &n) || !n)
		return false;
	s->context = eglCreateContext(s->egl, config, EGL_NO_CONTEXT, plain);
	if (s->context == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(s->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, s->context))
		return false;
	s->image_new = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	s->image_free = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	s->image_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	v = shader(GL_VERTEX_SHADER, vertex_source);
	f = shader(GL_FRAGMENT_SHADER, fragment_source);
	if (!s->image_new || !s->image_free || !s->image_texture || !v || !f)
		return false;
	s->program = glCreateProgram();
	glAttachShader(s->program, v);
	glAttachShader(s->program, f);
	glLinkProgram(s->program);
	glGetProgramiv(s->program, GL_LINK_STATUS, &ok);
	s->size = glGetUniformLocation(s->program, "size");
	s->corner = glGetUniformLocation(s->program, "corner");
	s->extent = glGetUniformLocation(s->program, "extent");
	s->turned = glGetUniformLocation(s->program, "turned");
	glGenVertexArrays(1, &s->vertices);
	return ok;
}

static EGLImageKHR import(struct screen *s, int width, int height, uint32_t format,
			  uint64_t modifier, int planes, const int *fd, const uint32_t *offset,
			  const uint32_t *pitch)
{
	static const EGLint plane_names[3][5] = {
		{ EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT,
		  EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
		  EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT },
		{ EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
		  EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
		  EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT },
		{ EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT,
		  EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
		  EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT },
	};
	EGLint a[7 + 3 * 10], n = 0;

	a[n++] = EGL_WIDTH;
	a[n++] = width;
	a[n++] = EGL_HEIGHT;
	a[n++] = height;
	a[n++] = EGL_LINUX_DRM_FOURCC_EXT;
	a[n++] = (EGLint)format;
	for (int i = 0; i < planes && i < 3; i++) {
		EGLint v[5] = { fd[i], (EGLint)offset[i], (EGLint)pitch[i],
				(EGLint)(modifier & 0xffffffff), (EGLint)(modifier >> 32) };

		for (int k = 0; k < (modifier == DRM_FORMAT_MOD_INVALID ? 3 : 5); k++) {
			a[n++] = plane_names[i][k];
			a[n++] = v[k];
		}
	}
	a[n] = EGL_NONE;
	return s->image_new(s->egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
}

bool screen_target(struct screen *s, int i, int fd)
{
	uint32_t offset = 0, pitch = (uint32_t)s->width;

	s->target_image[i] = import(s, s->width / 4, s->height * 3 / 2, DRM_FORMAT_ABGR8888,
				    DRM_FORMAT_MOD_INVALID, 1, &fd, &offset, &pitch);
	if (!s->target_image[i]) {
		note("the GPU can't draw in the encoder's memory: 0x%x", eglGetError());
		return false;
	}
	glGenTextures(1, &s->target_texture[i]);
	glBindTexture(GL_TEXTURE_2D, s->target_texture[i]);
	s->image_texture(GL_TEXTURE_2D, s->target_image[i]);
	glGenFramebuffers(1, &s->target[i]);
	glBindFramebuffer(GL_FRAMEBUFFER, s->target[i]);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
			       s->target_texture[i], 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
		return true;
	note("the GPU can't draw in the encoder's memory");
	return false;
}

/* ---- The picture on the screen ---- */

static void forget(struct screen *s, struct known *k)
{
	if (k->texture)
		glDeleteTextures(1, &k->texture);
	if (k->image)
		s->image_free(s->egl, k->image);
	*k = (struct known){ 0 };
}

/* The GPU's texture of the buffer; 0: it can't have one */
static GLuint texture_of(struct screen *s, const drmModeFB2 *fb)
{
	uint64_t modifier = fb->flags & DRM_MODE_FB_MODIFIERS ? fb->modifier : DRM_FORMAT_MOD_INVALID;
	struct known *k, *oldest = s->known;
	int fd[3] = { -1, -1, -1 }, planes = 0;
	int64_t now = now_ns();
	struct stat st;

	for (; planes < 3 && fb->handles[planes]; planes++)
		if (drmPrimeHandleToFD(s->fd, fb->handles[planes], O_CLOEXEC, &fd[planes]))
			break;
	if (fd[0] < 0 || fstat(fd[0], &st))
		st.st_ino = 0;
	for (k = s->known; k < s->known + KNOWN; k++) {
		if (k->image && k->id == st.st_ino)
			break;
		if (k->image && now - k->used > KNOWN_NS)
			forget(s, k);
		if (k->used < oldest->used)
			oldest = k;
	}
	if (st.st_ino && k == s->known + KNOWN) {
		k = oldest;
		forget(s, k);
		k->image = import(s, (int)fb->width, (int)fb->height, fb->pixel_format, modifier,
				  planes, fd, fb->offsets, fb->pitches);
		if (k->image) {
			k->id = st.st_ino;
			glGenTextures(1, &k->texture);
			glBindTexture(GL_TEXTURE_EXTERNAL_OES, k->texture);
			s->image_texture(GL_TEXTURE_EXTERNAL_OES, k->image);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		} else if (!s->warned) {
			note("the GPU can't read the screen: %.4s %ux%u modifier %llx: 0x%x",
			     (const char *)&fb->pixel_format, fb->width, fb->height,
			     (unsigned long long)modifier, eglGetError());
			s->warned = true;
		}
	}
	for (int i = 0; i < 3; i++)
		if (fd[i] >= 0)
			close(fd[i]);
	if (!st.st_ino || !k->image)
		return 0;
	k->used = now;
	return k->texture;
}

static void close_handles(struct screen *s, const drmModeFB2 *fb)
{
	for (int i = 0; i < 4; i++) {
		bool again = false;

		for (int j = 0; j < i; j++)
			again |= fb->handles[j] == fb->handles[i];
		if (fb->handles[i] && !again)
			drmCloseBufferHandle(s->fd, fb->handles[i]);
	}
}

bool screen_draw(struct screen *s, int target)
{
	drmModeCrtc *k = s->crtc ? drmModeGetCrtc(s->fd, s->crtc) : NULL;
	drmModeFB2 *fb = k && k->buffer_id ? drmModeGetFB2(s->fd, k->buffer_id) : NULL;
	GLuint texture = 0;

	if (fb && fb->handles[0]) {
		look_at_rate(s, k);
		texture = texture_of(s, fb);
		close_handles(s, fb);
	} else {
		/* It went off: look for the one that is on now */
		s->crtc = 0;
	}
	if (texture) {
		struct view v = view_of((int)fb->width, (int)fb->height, s->width, s->height);

		glUseProgram(s->program);
		glBindVertexArray(s->vertices);
		glUniform2f(s->size, (float)s->width, (float)s->height);
		glUniform2f(s->corner, v.x, v.y);
		glUniform2f(s->extent, v.w, v.h);
		glUniform1i(s->turned, v.turned);
		glViewport(0, 0, s->width / 4, s->height * 3 / 2);
		glBindFramebuffer(GL_FRAMEBUFFER, s->target[target]);
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		/* The encoder doesn't wait for the GPU, so do that here */
		glFinish();
	}
	drmModeFreeFB2(fb);
	drmModeFreeCrtc(k);
	return texture;
}

int64_t screen_wait(struct screen *s)
{
	static const struct timespec moment = { .tv_nsec = 16 * NS_PER_MS };
	drmVBlank v = { 0 };

	if (!s->crtc || now_ns() - s->looked > LOOK_NS)
		look(s);
	if (s->crtc) {
		v.request.type = (s->counted ? DRM_VBLANK_ABSOLUTE | DRM_VBLANK_NEXTONMISS :
					       DRM_VBLANK_RELATIVE) |
				 (s->pipe == 1 ? DRM_VBLANK_SECONDARY :
				  s->pipe > 1  ? s->pipe << DRM_VBLANK_HIGH_CRTC_SHIFT :
						 0);
		v.request.sequence = s->counted ? s->last + (uint32_t)s->step : 1;
		if (!drmWaitVBlank(s->fd, &v)) {
			s->last = v.reply.sequence;
			s->counted = true;
			return v.reply.tval_sec * NS_PER_SEC + v.reply.tval_usec * 1000;
		}
		s->crtc = 0;
	}
	nanosleep(&moment, NULL);
	return -1;
}

/* ---- */

struct screen *screen_open(void)
{
	struct screen *s = calloc(1, sizeof(*s));
	int turn;

	if (!s)
		return NULL;
	s->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (s->fd < 0) {
		note("/dev/dri/card0: %s", strerror(errno));
		free(s);
		return NULL;
	}
	/* Only one program can be master, and that is Weston, also after a restart */
	drmDropMaster(s->fd);
	board_read(BOARD_FILE, &s->board);
	look(s);
	if (!s->width || !s->crtc) {
		note("no screen is on");
		screen_close(s);
		return NULL;
	}
	if (s->height > s->width) {
		turn = s->width;
		s->width = s->height;
		s->height = turn;
	}
	if (!gpu_open(s)) {
		note("the GPU doesn't start: 0x%x", eglGetError());
		screen_close(s);
		return NULL;
	}
	return s;
}

void screen_size(const struct screen *s, int *width, int *height)
{
	*width = s->width;
	*height = s->height;
}

double screen_rate(const struct screen *s)
{
	return s->hz / s->step;
}

void screen_close(struct screen *s)
{
	if (!s)
		return;
	if (s->context) {
		for (int i = 0; i < KNOWN; i++)
			forget(s, &s->known[i]);
		for (int i = 0; i < PICTURES; i++) {
			glDeleteFramebuffers(1, &s->target[i]);
			glDeleteTextures(1, &s->target_texture[i]);
			if (s->target_image[i])
				s->image_free(s->egl, s->target_image[i]);
		}
		eglMakeCurrent(s->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		eglDestroyContext(s->egl, s->context);
	}
	if (s->egl)
		eglTerminate(s->egl);
	if (s->gbm)
		gbm_device_destroy(s->gbm);
	close(s->fd);
	free(s);
}
