#include "platform.h"
#include "intake.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GLES2/gl2ext.h>
#include <android/log.h>

#include "surface/android_refs.h"

#define TAG COUNTERTOP_PREFIX "-camera"
#define logw(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

// The system's classes free themselves through bionic's operator delete, which is free().
#define CONSUMER_BYTES 4096
#define SURFACE_BYTES 4096
#define GRAPHIC_BUFFER_BYTES 1024

#define GRALLOC_USAGE_SW_READ_OFTEN 0x3
#define GRALLOC_USAGE_HW_TEXTURE 0x100
#define GRALLOC_USAGE_HW_RENDER 0x200
#define PIXEL_FORMAT_RGBA_8888 1

namespace android {
class BufferItem;
class IGraphicBufferConsumer : public virtual RefBase {};
class IGraphicBufferAlloc : public virtual RefBase {};
class ConsumerBase : public virtual RefBase {
public:
	struct FrameAvailableListener : public virtual RefBase {
		virtual void onFrameAvailable(const BufferItem &) = 0;
		virtual void onFrameReplaced(const BufferItem &) {}
	};
};
}

using android::ConsumerBase;
using android::IGraphicBufferConsumer;
using android::IGraphicBufferProducer;

struct weak_listener {
	ConsumerBase::FrameAvailableListener *pointer;
	void *refs;
};

extern "C" {
void queue_new(void **producer, void **consumer, void *const *alloc) __asm__(
	"_ZN7android11BufferQueue17createBufferQueueEPNS_2spINS_22IGraphicBufferProducerEEEPNS1_INS_22IGraphicBufferConsumerEEERKNS1_INS_19IGraphicBufferAllocEEE");
int producer_async(void *self, bool on) __asm__("_ZN7android19BufferQueueProducer12setAsyncModeEb");
void consumer_new(void *self, void *const *queue, uint32_t tex, uint32_t target, bool fence, bool app) __asm__(
	"_ZN7android10GLConsumerC1ERKNS_2spINS_22IGraphicBufferConsumerEEEjjbb");
int consumer_size(void *self, uint32_t w, uint32_t h) __asm__("_ZN7android10GLConsumer20setDefaultBufferSizeEjj");
int consumer_update(void *self) __asm__("_ZN7android10GLConsumer14updateTexImageEv");
int64_t consumer_time(void *self) __asm__("_ZN7android10GLConsumer12getTimestampEv");
void consumer_listen(void *self, const weak_listener *listener) __asm__(
	"_ZN7android12ConsumerBase25setFrameAvailableListenerERKNS_2wpINS0_22FrameAvailableListenerEEE");
void consumer_abandon(void *self) __asm__("_ZN7android12ConsumerBase7abandonEv");
void surface_new(void *self, void *const *producer, bool app) __asm__(
	"_ZN7android7SurfaceC1ERKNS_2spINS_22IGraphicBufferProducerEEEb");
void *ref_weak(const android::RefBase *self, const void *id) __asm__("_ZNK7android7RefBase10createWeakEPKv");
void weak_drop(void *refs, const void *id) __asm__("_ZN7android7RefBase12weakref_type7decWeakEPKv");
void buffer_new(void *self, uint32_t w, uint32_t h, int format, uint32_t usage, const void *name) __asm__(
	"_ZN7android13GraphicBufferC1EjjijNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE");
int buffer_check(const void *self) __asm__("_ZNK7android13GraphicBuffer9initCheckEv");
void *buffer_native(const void *self) __asm__("_ZNK7android13GraphicBuffer15getNativeBufferEv");
int buffer_lock(void *self, uint32_t usage, void **at) __asm__("_ZN7android13GraphicBuffer4lockEjPPv");
int buffer_unlock(void *self) __asm__("_ZN7android13GraphicBuffer6unlockEv");
}

struct native_base {
	int magic, version;
	void *reserved[4];
	void (*incRef)(native_base *);
	void (*decRef)(native_base *);
};

struct native_buffer {
	native_base common;
	int width, height, stride;
};

struct arrival : ConsumerBase::FrameAvailableListener {
	explicit arrival(int fd) : wake(fd) {}
	static void *operator new(size_t n) { return malloc(n); }
	static void operator delete(void *p) { free(p); }
	void onFrameAvailable(const android::BufferItem &) override {
		char c = 0;
		(void)!write(wake, &c, 1);
	}
	const int wake;
};

struct intake {
	IGraphicBufferProducer *producer;
	ConsumerBase *consumer;
	arrival *listener;
	GLuint tex;
	int64_t last;
};

struct readable {
	void *buffer;
	native_buffer *native;
};

intake *intake_open(EGLDisplay, int w, int h, int wake, void **camera) {
	auto in = static_cast<intake *>(calloc(1, sizeof(intake)));
	void *producer = nullptr, *queue = nullptr, *alloc = nullptr;
	queue_new(&producer, &queue, &alloc);
	in->producer = static_cast<IGraphicBufferProducer *>(producer);
	if (!producer || !queue) {
		logw("intake: no buffer queue");
		intake_close(in);
		return nullptr;
	}
	glGenTextures(1, &in->tex);
	void *room = calloc(1, CONSUMER_BYTES);
	consumer_new(room, &queue, in->tex, GL_TEXTURE_EXTERNAL_OES, true, false);
	in->consumer = static_cast<ConsumerBase *>(room);
	in->consumer->incStrong(in);
	static_cast<IGraphicBufferConsumer *>(queue)->decStrong(&queue);
	consumer_size(room, static_cast<uint32_t>(w), static_cast<uint32_t>(h));

	in->listener = new arrival(wake);
	in->listener->incStrong(in);
	weak_listener weak = {in->listener, ref_weak(in->listener, &weak)};
	consumer_listen(room, &weak);
	weak_drop(weak.refs, &weak);
	// Stopping the preview blocks while the camera waits for a free buffer.
	if (int st = producer_async(producer, true)) logw("intake: async queue: %d", st);
	*camera = producer;
	return in;
}

int intake_next(intake *in, GLuint *tex, int64_t *ns) {
	bool fresh = false;
	for (;;) {
		if (consumer_update(in->consumer) != 0) break;
		int64_t at = consumer_time(in->consumer);
		if (at == in->last) break;
		in->last = at;
		fresh = true;
	}
	if (!fresh) return 0;
	*tex = in->tex;
	*ns = in->last;
	return 1;
}

void intake_done(intake *) {}

void intake_close(intake *in) {
	if (!in) return;
	if (in->consumer) {
		consumer_abandon(in->consumer);
		in->consumer->decStrong(in);
	}
	if (in->listener) in->listener->decStrong(in);
	if (in->producer) in->producer->decStrong(&in->producer);
	free(in);
}

ANativeWindow *producer_window(void *producer) {
	void *room = calloc(1, SURFACE_BYTES);
	surface_new(room, &producer, false);
	// ANativeWindow sits after RefBase, Surface's primary base.
	auto window = reinterpret_cast<ANativeWindow *>(static_cast<char *>(room) + 2 * sizeof(void *));
	ANativeWindow_acquire(window);
	return window;
}

readable *readable_open(int w, int h) {
	auto r = static_cast<readable *>(calloc(1, sizeof(readable)));
	void *room = calloc(1, GRAPHIC_BUFFER_BYTES);
	// An all-zero libc++ string is the empty string.
	const uint32_t name[3] = {};
	buffer_new(room, static_cast<uint32_t>(w), static_cast<uint32_t>(h), PIXEL_FORMAT_RGBA_8888,
		GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER, name);
	r->buffer = room;
	r->native = static_cast<native_buffer *>(buffer_native(room));
	r->native->common.incRef(&r->native->common);
	if (buffer_check(room) == 0) return r;
	logw("intake: no %dx%d buffer", w, h);
	readable_close(r);
	return nullptr;
}

EGLClientBuffer readable_client(readable *b) { return reinterpret_cast<EGLClientBuffer>(b->native); }

const unsigned char *readable_lock(readable *b, int *stride) {
	void *at = nullptr;
	*stride = b->native->stride * 4;
	return buffer_lock(b->buffer, GRALLOC_USAGE_SW_READ_OFTEN, &at) == 0 ? static_cast<unsigned char *>(at) : nullptr;
}

void readable_unlock(readable *b) { buffer_unlock(b->buffer); }

void readable_close(readable *b) {
	if (!b) return;
	b->native->common.decRef(&b->native->common);
	free(b);
}
