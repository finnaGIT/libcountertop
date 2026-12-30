#include "platform.h"
#include "intake.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#define TAG COUNTERTOP_PREFIX "-camera"
#define logw(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define CACHE 8

typedef EGLClientBuffer (*client_fn)(const struct AHardwareBuffer *);

typedef struct {
	AHardwareBuffer *buffer;
	EGLImageKHR image;
	GLuint tex;
} cached;

struct intake {
	EGLDisplay dpy;
	AImageReader *reader;
	AImage *held;
	int wake;
	cached cache[CACHE];
	int next;
	PFNEGLCREATEIMAGEKHRPROC image;
	PFNEGLDESTROYIMAGEKHRPROC unimage;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
};

struct readable {
	AHardwareBuffer *buffer;
};

static EGLClientBuffer client(const AHardwareBuffer *b) {
	static client_fn get;
	if (!get) get = (client_fn)eglGetProcAddress("eglGetNativeClientBufferANDROID");
	return get ? get(b) : NULL;
}

static void arrived(void *ctx, AImageReader *r) {
	intake *in = ctx;
	char c = 0;
	(void)!write(in->wake, &c, 1);
}

intake *intake_open(EGLDisplay dpy, int w, int h, int wake, void **camera) {
	intake *in = calloc(1, sizeof *in);
	in->dpy = dpy;
	in->wake = wake;
	in->image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	in->unimage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	in->target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	ANativeWindow *window = NULL;
	AImageReader_ImageListener listen = {.context = in, .onImageAvailable = arrived};
	if (!in->image || !in->unimage || !in->target ||
		AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 6,
			&in->reader) != AMEDIA_OK ||
		AImageReader_getWindow(in->reader, &window) != AMEDIA_OK ||
		AImageReader_setImageListener(in->reader, &listen) != AMEDIA_OK) {
		logw("intake: image reader %dx%d", w, h);
		intake_close(in);
		return NULL;
	}
	*camera = window;
	return in;
}

static GLuint texture(intake *in, AHardwareBuffer *b) {
	for (int i = 0; i < CACHE; i++)
		if (in->cache[i].buffer == b && in->cache[i].image) return in->cache[i].tex;
	cached *c = &in->cache[in->next];
	in->next = (in->next + 1) % CACHE;
	if (c->image) in->unimage(in->dpy, c->image);
	if (c->tex) glDeleteTextures(1, &c->tex);
	memset(c, 0, sizeof *c);
	EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
	c->image = in->image(in->dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client(b), attrs);
	if (c->image == EGL_NO_IMAGE_KHR) {
		logw("intake: EGL image: 0x%x", eglGetError());
		c->image = NULL;
		return 0;
	}
	glGenTextures(1, &c->tex);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, c->tex);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	in->target(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)c->image);
	c->buffer = b;
	return c->tex;
}

int intake_next(intake *in, GLuint *tex, int64_t *ns) {
	if (AImageReader_acquireLatestImage(in->reader, &in->held) != AMEDIA_OK || !in->held) return 0;
	AHardwareBuffer *b = NULL;
	AImage_getTimestamp(in->held, ns);
	*tex = AImage_getHardwareBuffer(in->held, &b) == AMEDIA_OK && b ? texture(in, b) : 0;
	return 1;
}

void intake_done(intake *in) {
	if (in->held) AImage_delete(in->held);
	in->held = NULL;
}

void intake_close(intake *in) {
	if (!in) return;
	intake_done(in);
	for (int i = 0; i < CACHE; i++)
		if (in->cache[i].image) in->unimage(in->dpy, in->cache[i].image);
	if (in->reader) AImageReader_delete(in->reader);
	free(in);
}

readable *readable_open(int w, int h) {
	AHardwareBuffer_Desc want = {.width = (uint32_t)w, .height = (uint32_t)h, .layers = 1,
		.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
			AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN};
	readable *r = calloc(1, sizeof *r);
	if (AHardwareBuffer_allocate(&want, &r->buffer) == 0) return r;
	free(r);
	return NULL;
}

EGLClientBuffer readable_client(readable *b) { return client(b->buffer); }

const unsigned char *readable_lock(readable *b, int *stride) {
	AHardwareBuffer_Desc is;
	AHardwareBuffer_describe(b->buffer, &is);
	*stride = (int)is.stride * 4;
	void *at = NULL;
	return AHardwareBuffer_lock(b->buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &at) == 0 ? at : NULL;
}

void readable_unlock(readable *b) { AHardwareBuffer_unlock(b->buffer, NULL); }

void readable_close(readable *b) {
	if (!b) return;
	AHardwareBuffer_release(b->buffer);
	free(b);
}
