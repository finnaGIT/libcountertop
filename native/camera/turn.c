#include "platform.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/log.h>

#include "intake.h"
#include "protocol.h"
#include "turn.h"

#define TAG COUNTERTOP_PREFIX "-camera"
#define logw(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define EGL_RECORDABLE 0x3142

typedef EGLBoolean (*when_fn)(EGLDisplay, EGLSurface, EGLnsecsANDROID);

typedef struct {
	EGLSurface surface;
	int w, h;
	GLfloat quad[16];
} output;

typedef struct {
	int w, h, orientation, changed;
	readable *buffer[2];
	EGLImageKHR image[2];
	GLuint tex[2], fbo[2];
	unsigned drawn;
	GLfloat quad[16];
	unsigned char *pix;
} picture;

struct turner {
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig config;
	output out[2];
	int outs;
	int quarters;
	picture own;
	intake *in;
	int wake[2];
	GLuint prog;
	GLint pos, uv;
	PFNEGLCREATEIMAGEKHRPROC image;
	PFNEGLDESTROYIMAGEKHRPROC unimage;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
	when_fn when;
};

static const char *vertex =
	"attribute vec2 pos;\n"
	"attribute vec2 uv;\n"
	"varying vec2 at;\n"
	"void main() { at = uv; gl_Position = vec4(pos, 0.0, 1.0); }\n";

static const char *fragment =
	"#extension GL_OES_EGL_image_external : require\n"
	"precision mediump float;\n"
	"uniform samplerExternalOES tex;\n"
	"varying vec2 at;\n"
	"void main() { gl_FragColor = texture2D(tex, at); }\n";

static GLuint shader(GLenum kind, const char *src) {
	GLuint s = glCreateShader(kind);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char why[512];
		glGetShaderInfoLog(s, sizeof why, NULL, why);
		logw("turn: shader: %s", why);
	}
	return s;
}

static void corner(GLfloat *q, int i, float x, float y, float u, float v, int quarters) {
	float s, t;
	if (quarters & TURN_MIRROR) u = 1 - u;
	switch (quarters & 3) {
	case 1: s = v, t = 1 - u; break;
	case 2: s = 1 - u, t = 1 - v; break;
	case 3: s = 1 - v, t = u; break;
	default: s = u, t = v; break;
	}
	q[i * 4] = x;
	q[i * 4 + 1] = y;
	q[i * 4 + 2] = s;
	q[i * 4 + 3] = t;
}

static int surface(turner *t, int i, ANativeWindow *win, int w, int h, int quarters) {
	output *o = &t->out[i];
	o->surface = eglCreateWindowSurface(t->dpy, t->config, win, NULL);
	if (o->surface == EGL_NO_SURFACE) {
		logw("turn: window surface %d: 0x%x", i, eglGetError());
		return -1;
	}
	o->w = w;
	o->h = h;
	for (int c = 0; c < 4; c++) {
		float u = c & 1, v = !(c & 2);
		corner(o->quad, c, u * 2 - 1, 1 - v * 2, u, v, quarters);
	}
	return 0;
}

turner *turn_open(ANativeWindow *main, int mw, int mh, ANativeWindow *sub, int sw, int sh, int cw, int ch, int quarters,
	void **camera) {
	turner *t = calloc(1, sizeof *t);
	t->wake[0] = t->wake[1] = -1;
	t->quarters = quarters;
	if (pipe2(t->wake, O_NONBLOCK | O_CLOEXEC) != 0) goto fail;
	t->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (t->dpy == EGL_NO_DISPLAY || !eglInitialize(t->dpy, NULL, NULL)) goto fail;
	EGLint want[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RECORDABLE, 1, EGL_NONE};
	EGLint n = 0;
	if (!eglChooseConfig(t->dpy, want, &t->config, 1, &n) || n < 1) goto fail;
	EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	t->ctx = eglCreateContext(t->dpy, t->config, EGL_NO_CONTEXT, ctx);
	if (t->ctx == EGL_NO_CONTEXT) goto fail;

	t->image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	t->unimage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	t->target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	t->when = (when_fn)eglGetProcAddress("eglPresentationTimeANDROID");
	if (!t->image || !t->unimage || !t->target || !t->when) {
		logw("turn: missing EGL extensions");
		goto fail;
	}

	if (surface(t, 0, main, mw, mh, quarters)) goto fail;
	t->outs = 1;
	if (sub) {
		if (surface(t, 1, sub, sw, sh, quarters)) goto fail;
		t->outs = 2;
	}
	if (!eglMakeCurrent(t->dpy, t->out[0].surface, t->out[0].surface, t->ctx)) goto fail;

	t->prog = glCreateProgram();
	glAttachShader(t->prog, shader(GL_VERTEX_SHADER, vertex));
	glAttachShader(t->prog, shader(GL_FRAGMENT_SHADER, fragment));
	glLinkProgram(t->prog);
	t->pos = glGetAttribLocation(t->prog, "pos");
	t->uv = glGetAttribLocation(t->prog, "uv");

	t->in = intake_open(t->dpy, cw, ch, t->wake[1], camera);
	if (!t->in) goto fail;
	return t;
fail:
	logw("turn: setup failed: 0x%x", eglGetError());
	turn_close(t);
	return NULL;
}

static void paint(turner *t, GLuint tex, int w, int h, const GLfloat *quad) {
	glViewport(0, 0, w, h);
	glUseProgram(t->prog);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
	glVertexAttribPointer(t->pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad);
	glVertexAttribPointer(t->uv, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad + 2);
	glEnableVertexAttribArray(t->pos);
	glEnableVertexAttribArray(t->uv);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void own_drop(turner *t) {
	picture *p = &t->own;
	for (int i = 0; i < 2; i++) {
		if (p->image[i]) t->unimage(t->dpy, p->image[i]);
		readable_close(p->buffer[i]);
		p->image[i] = NULL;
		p->buffer[i] = NULL;
	}
	free(p->pix);
	p->pix = NULL;
}

static int own_open(turner *t) {
	picture *p = &t->own;
	glDeleteFramebuffers(2, p->fbo);
	glDeleteTextures(2, p->tex);
	memset(p->fbo, 0, sizeof p->fbo);
	memset(p->tex, 0, sizeof p->tex);
	own_drop(t);
	p->drawn = 0;
	p->changed = 0;
	if (!p->w) return 0;
	p->pix = malloc((size_t)p->w * p->h * 4);
	if (!p->pix) return -1;
	glGenTextures(2, p->tex);
	glGenFramebuffers(2, p->fbo);
	int bad = 0;
	EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
	for (int i = 0; i < 2; i++) {
		p->buffer[i] = readable_open(p->w, p->h);
		if (!p->buffer[i]) return -1;
		p->image[i] = t->image(t->dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, readable_client(p->buffer[i]), attrs);
		if (!p->image[i]) return -1;
		glBindTexture(GL_TEXTURE_2D, p->tex[i]);
		t->target(GL_TEXTURE_2D, (GLeglImageOES)p->image[i]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glBindFramebuffer(GL_FRAMEBUFFER, p->fbo[i]);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p->tex[i], 0);
		bad |= glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (bad) logw("turn: own picture %dx%d: 0x%x", p->w, p->h, glGetError());
	for (int c = 0; c < 4; c++) {
		float a = c & 1, b = (c & 2) >> 1, u = a, v = b;
		switch (p->orientation) {
		case 1: u = 1 - b, v = a; break;
		case 2: u = 1 - a, v = 1 - b; break;
		case 3: u = b, v = 1 - a; break;
		}
		corner(p->quad, c, a * 2 - 1, b * 2 - 1, u, v, t->quarters);
	}
	return bad ? -1 : 0;
}

static const unsigned char *own_read(picture *p, readable *b) {
	int stride = 0;
	const unsigned char *at = readable_lock(b, &stride);
	if (!at) return NULL;
	size_t row = (size_t)p->w * 4;
	for (int y = 0; y < p->h; y++) memcpy(p->pix + y * row, at + (size_t)y * stride, row);
	readable_unlock(b);
	return p->pix;
}

// The picture read is the one drawn a camera frame earlier.
static const unsigned char *own_frame(turner *t, GLuint tex) {
	picture *p = &t->own;
	if (!p->w && !p->changed) return NULL;
	if (!eglMakeCurrent(t->dpy, t->out[0].surface, t->out[0].surface, t->ctx)) return NULL;
	if (p->changed && own_open(t) != 0) {
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		logw("turn: no own picture at %dx%d", p->w, p->h);
		p->w = p->h = 0;
	}
	if (!p->w) return NULL;
	const unsigned char *got = p->drawn ? own_read(p, p->buffer[(p->drawn - 1) & 1]) : NULL;
	glBindFramebuffer(GL_FRAMEBUFFER, p->fbo[p->drawn & 1]);
	paint(t, tex, p->w, p->h, p->quad);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glFlush();
	p->drawn++;
	return got;
}

static unsigned char *readback(output *o) {
	size_t row = (size_t)o->w * 4;
	unsigned char *pix = malloc(row * o->h);
	unsigned char *line = malloc(row);
	if (!pix || !line) {
		free(pix);
		free(line);
		return NULL;
	}
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, o->w, o->h, GL_RGBA, GL_UNSIGNED_BYTE, pix);
	for (int y = 0; y < o->h / 2; y++) {
		unsigned char *a = pix + (size_t)y * row, *b = pix + (size_t)(o->h - 1 - y) * row;
		memcpy(line, a, row);
		memcpy(a, b, row);
		memcpy(b, line, row);
	}
	free(line);
	return pix;
}

int turn_fd(turner *t) { return t->wake[0]; }

void turn_own(turner *t, int w, int h, int orientation) {
	t->own.w = w;
	t->own.h = h;
	t->own.orientation = orientation;
	t->own.changed = 1;
}

int turn_frame(turner *t, unsigned char **still, int want, const unsigned char **own) {
	char drop[64];
	int came = 0;
	while (read(t->wake[0], drop, sizeof drop) > 0) came = 1;
	if (!came || !eglMakeCurrent(t->dpy, t->out[0].surface, t->out[0].surface, t->ctx)) return 0;
	GLuint tex = 0;
	int64_t ns = 0;
	if (!intake_next(t->in, &tex, &ns)) return 0;
	if (tex) {
		for (int i = 0; i < t->outs; i++) {
			output *o = &t->out[i];
			int shown = want & (1 << i), read = i == 0 && still && !*still;
			if (!shown && !read) continue;
			if (!eglMakeCurrent(t->dpy, o->surface, o->surface, t->ctx)) continue;
			paint(t, tex, o->w, o->h, o->quad);
			if (read) *still = readback(o);
			if (!shown) continue;
			t->when(t->dpy, o->surface, ns);
			eglSwapBuffers(t->dpy, o->surface);
		}
		if (own) *own = own_frame(t, tex);
	}
	intake_done(t->in);
	return 1;
}

void turn_close(turner *t) {
	if (!t) return;
	if (t->dpy != EGL_NO_DISPLAY && t->dpy) {
		intake_close(t->in);
		own_drop(t);
		eglMakeCurrent(t->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		for (int i = 0; i < 2; i++)
			if (t->out[i].surface) eglDestroySurface(t->dpy, t->out[i].surface);
		if (t->ctx) eglDestroyContext(t->dpy, t->ctx);
	}
	for (int i = 0; i < 2; i++)
		if (t->wake[i] >= 0) close(t->wake[i]);
	free(t);
}

