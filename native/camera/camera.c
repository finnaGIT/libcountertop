#include "platform.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include "cam2.h"
#include "intake.h"
#include "protocol.h"
#include "turn.h"
#if __ANDROID_API__ < 26
extern int codec_input(void *codec, void **gbp) __asm__("_ZN7android10MediaCodec18createInputSurfaceEPNS_2spINS_22IGraphicBufferProducerEEE");
extern int codec_idr(void *codec) __asm__("_ZN7android10MediaCodec15requestIDRFrameEv");
#endif

#define TAG COUNTERTOP_PREFIX "-camera"
#define logi(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define logw(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define COLOR_FORMAT_SURFACE 0x7F000789
#define COLOR_FORMAT_YUV420SP 21
#define COLOR_FORMAT_YUV420P 19
#define CARD_FPS 2
#define DRAIN_US 5000
#define AVC_LEVEL_31 0x200
#define AVC_LEVEL_5 0x4000
#define USER_SWITCHED 1
#define MAIN 0
#define SUB 1

extern void ps_self(void **sret) __asm__("_ZN7android12ProcessState4selfEv");
extern void ps_start_pool(void *self) __asm__("_ZN7android12ProcessState15startThreadPoolEv");
extern void *s16_ctor(void *self, const char *s) __asm__("_ZN7android8String16C1EPKc");
extern void *s8_ctor(void *self, const char *s) __asm__("_ZN7android7String8C1EPKc");
extern void cam_service(void **sret) __asm__("_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE16getCameraServiceEv");
extern void cam_event(void *sret, void *svc, int event, const void *args)
	__asm__("_ZN7android8hardware15BpCameraService17notifySystemEventEiRKNSt3__16vectorIiNS2_9allocatorIiEEEE");
extern void cam_connect(void **sret, int id, const void *pkg, int uid, int pid) __asm__("_ZN7android6Camera7connectEiRKNS_8String16Eii");
extern void cam_params(void **sret, const void *cam) __asm__("_ZNK7android6Camera13getParametersEv");
extern int cam_set_params(void *cam, const void *params) __asm__("_ZN7android6Camera13setParametersERKNS_7String8E");
extern int cam_target(void *cam, const void *gbp) __asm__("_ZN7android6Camera16setPreviewTargetERKNS_2spINS_22IGraphicBufferProducerEEE");
extern int cam_start(void *cam) __asm__("_ZN7android6Camera12startPreviewEv");
extern void cam_stop(void *cam) __asm__("_ZN7android6Camera11stopPreviewEv");
extern void cam_disconnect(void *cam) __asm__("_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE10disconnectEv");
extern void surface_gbp(void **sret, const void *surface) __asm__("_ZNK7android7Surface25getIGraphicBufferProducerEv");

typedef struct {
	AMediaCodec *codec[2];
	ANativeWindow *win[2];
#if __ANDROID_API__ < 26
 void *gbp[2];
#endif
	void *cam;
	cam2 *c2;
	int resting;
	uint32_t w, h;
	uint32_t profile;
	int still;
	int want;
	uint32_t own[OWN_WORDS];
	uint8_t *card[2];
	uint32_t cw[2], ch[2];
	char *extra;
	char range[32];
	turner *turn;
} session;

static int read_full(int fd, void *buf, size_t len) {
	char *p = buf;
	while (len) {
		ssize_t r = read(fd, p, len);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p += r;
		len -= r;
	}
	return 0;
}

static int send_all(int fd, struct iovec *iov, int n, size_t total) {
	struct msghdr msg = {0};
	msg.msg_iov = iov;
	msg.msg_iovlen = n;
	while (total) {
		ssize_t w = sendmsg(fd, &msg, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return -1;
		total -= w;
		while (w > 0 && msg.msg_iovlen) {
			size_t take = (size_t)w < msg.msg_iov->iov_len ? (size_t)w : msg.msg_iov->iov_len;
			msg.msg_iov->iov_base = (char *)msg.msg_iov->iov_base + take;
			msg.msg_iov->iov_len -= take;
			w -= take;
			if (!msg.msg_iov->iov_len) {
				msg.msg_iov++;
				msg.msg_iovlen--;
			}
		}
	}
	return 0;
}

static char *with(const char *params, const char *key, const char *value) {
	size_t n = strlen(params) + strlen(key) + strlen(value) + 2;
	char *out = malloc(n);
	const char *at = strstr(params, key);
	if (!at || (at != params && at[-1] != ';')) {
		snprintf(out, n, "%s;%s%s", params, key, value);
		return out;
	}
	const char *end = strchr(at, ';');
	snprintf(out, n, "%.*s%s%s%s", (int)(at - params), params, key, value, end ? end : "");
	return out;
}

static char *merged(const char *params, const char *extra) {
	char *out = strdup(params);
	char *copy = strdup(extra);
	for (char *save = NULL, *kv = strtok_r(copy, ";", &save); kv; kv = strtok_r(NULL, ";", &save)) {
		char *eq = strchr(kv, '=');
		if (!eq || eq == kv) continue;
		char key[128];
		size_t n = (size_t)(eq - kv) + 1;
		if (n >= sizeof key) continue;
		memcpy(key, kv, n);
		key[n] = 0;
		char *next = with(out, key, eq + 1);
		free(out);
		out = next;
	}
	free(copy);
	return out;
}

static char *camera1(session *s, const char *extra) {
	const char *at = strstr(extra, "fps-range=");
	if (!at || (at != extra && at[-1] != ';')) return strdup(extra);
	const char *v = at + strlen("fps-range=");
	char range[32];
	int lo, hi;
	if (!strncmp(v, "auto", 4)) snprintf(range, sizeof range, "%s", s->range);
	else if (sscanf(v, "%d,%d", &lo, &hi) == 2) snprintf(range, sizeof range, "%d,%d", lo * 1000, hi * 1000);
	else range[0] = 0;
	const char *end = strchr(at, ';');
	size_t n = strlen(extra) + sizeof range + 32;
	char *out = malloc(n);
	snprintf(out, n, "%.*s%s%s%s", (int)(at - extra), extra, range[0] ? "preview-fps-range=" : "", range,
		end ? end : "");
	return out;
}

static int apply(session *s, const char *raw) {
	void *got = NULL;
	cam_params(&got, s->cam);
	char *extra = camera1(s, raw);
	char *all = merged(got ? (const char *)got : "", extra);
	void *params = NULL;
	s8_ctor(&params, all);
	int r = cam_set_params(s->cam, &params);
	if (r != 0) logw("setParameters %s: %d", extra, r);
	free(all);
	free(extra);
	return r;
}

static void sizes(const char *params) {
	static int said;
	if (said++) return;
	size_t n = strlen(params);
	for (size_t at = 0; at < n; at += 900) logi("params %zu: %.900s", at / 900, params + at);
}

static void close_session(session *s) {
	cam2_close(s->c2);
	s->c2 = NULL;
	if (s->cam) {
		cam_stop(s->cam);
		cam_disconnect(s->cam);
		s->cam = NULL;
	}
	turn_close(s->turn);
	s->turn = NULL;
	for (int i = 0; i < 2; i++) {
		if (s->codec[i]) {
			AMediaCodec_stop(s->codec[i]);
			AMediaCodec_delete(s->codec[i]);
			s->codec[i] = NULL;
		}
		if (s->win[i]) {
			ANativeWindow_release(s->win[i]);
			s->win[i] = NULL;
		}
		free(s->card[i]);
		s->card[i] = NULL;
	}
}

#if __ANDROID_API__ >= 26
static int producer(ANativeWindow *win, void **gbp) {
	// ANativeWindow sits after RefBase, Surface's primary base.
	*gbp = NULL;
	surface_gbp(gbp, (char *)win - 2 * sizeof(void *));
	return *gbp ? 0 : -1;
}
#endif

static int open_encoder(session *s, int at, uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate, uint32_t keyframe,
	int32_t color) {
	AMediaCodec **codec = &s->codec[at];
	*codec = AMediaCodec_createEncoderByType("video/avc");
	if (!*codec) return ERR_ENCODER;
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)w);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)h);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, color);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, (int32_t)bitrate);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, (int32_t)fps);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, (int32_t)keyframe);
	AMediaFormat_setInt32(f, "profile", (int32_t)s->profile);
	AMediaFormat_setInt32(f, "level", s->profile == AVC_PROFILE_HIGH ? AVC_LEVEL_5 : AVC_LEVEL_31);
	media_status_t st = AMediaCodec_configure(*codec, f, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
	AMediaFormat_delete(f);
	if (st != AMEDIA_OK) {
		logw("encoder configure %dx%d@%u profile %u: %d", w, h, fps, s->profile, st);
		return ERR_ENCODER;
	}
	if (color != COLOR_FORMAT_SURFACE) return AMediaCodec_start(*codec) == AMEDIA_OK ? OK : ERR_ENCODER;
	#if __ANDROID_API__ >= 26
 if (AMediaCodec_createInputSurface(*codec, &s->win[at]) != AMEDIA_OK || !s->win[at]) return ERR_ENCODER;
#else
 int r = codec_input(*(void **)*codec, &s->gbp[at]);
 if (r != 0 || !s->gbp[at]) { logw("encoder input surface: %d", r); return ERR_ENCODER; }
#endif
	if (AMediaCodec_start(*codec) != AMEDIA_OK) return ERR_ENCODER;
	return OK;
}

static int open_camera(session *s, uint32_t w, uint32_t h, uint32_t fps, uint32_t sw, uint32_t sh, uint32_t quarters) {
	uint32_t cw = (quarters & 1) ? h : w, ch = (quarters & 1) ? w : h;
	void *drawn = NULL;
#if __ANDROID_API__ < 26
	for (int i = 0; i < 2; i++)
		if (s->gbp[i]) s->win[i] = producer_window(s->gbp[i]);
#endif
	s->turn = turn_open(s->win[MAIN], (int)w, (int)h, sw ? s->win[SUB] : NULL, (int)sw, (int)sh, (int)cw, (int)ch,
		(int)quarters, &drawn);
	if (!s->turn) return ERR_CAMERA;
	void *svc = NULL;
	cam_service(&svc);
	if (!svc) return ERR_CAMERA;
	int users[1] = {0};
	int *vec[3] = {users, users + 1, users + 1};
	int status[8] = {0};
	cam_event(status, svc, USER_SWITCHED, vec);

	if (cam2_present()) {
		ANativeWindow *out = drawn;
		s->c2 = cam2_open(&out, 1, s->extra);
		return s->c2 ? OK : ERR_CAMERA;
	}

	void *pkg = NULL;
	s16_ctor(&pkg, COUNTERTOP_PREFIX "");
	for (int tries = 0; tries < 5 && !s->cam; tries++) {
		if (tries) usleep(200000);
		cam_connect(&s->cam, 0, &pkg, -1, -1);
	}
	if (!s->cam) return ERR_CAMERA;

	void *got = NULL;
	cam_params(&got, s->cam);
	sizes(got ? (const char *)got : "");
	const char *was = got ? strstr((const char *)got, "preview-fps-range=") : NULL;
	if (was && (was == (const char *)got || was[-1] == ';'))
		sscanf(was + strlen("preview-fps-range="), "%31[0-9,]", s->range);
	char size[32];
	snprintf(size, sizeof size, "%ux%u", cw, ch);
	char *c = with(got ? (const char *)got : "", "preview-size=", size);
	if (s->extra && *s->extra) {
		char *x = camera1(s, s->extra);
		char *e = merged(c, x);
		free(x);
		free(c);
		c = e;
	}
	void *params = NULL;
	s8_ctor(&params, c);
	int r = cam_set_params(s->cam, &params);
	free(c);
	if (r != 0) {
		logw("setParameters %ux%u@%u extra %s: %d", cw, ch, fps, s->extra ? s->extra : "", r);
		return ERR_ARGS;
	}

	void *gbp = drawn;
#if __ANDROID_API__ >= 26
	if (producer(drawn, &gbp) != 0) return ERR_CAMERA;
#endif
	if (cam_target(s->cam, &gbp) != 0) return ERR_CAMERA;
	if (cam_start(s->cam) != 0) return ERR_CAMERA;
	return OK;
}

#if __ANDROID_API__ < 26
static void request_key(session *s) {
	for (int i = 0; i < 2; i++) {
		if (!s->codec[i]) continue;
		int st = codec_idr(*(void **)s->codec[i]);
		if (st != 0) logw("requestIDRFrame on stream %d: %d", i, st);
	}
}

#else
static void request_key(session *s) {
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setInt32(f, "request-sync", 0);
	for (int i = 0; i < 2; i++) {
		if (!s->codec[i]) continue;
		media_status_t st = AMediaCodec_setParameters(s->codec[i], f);
		if (st != AMEDIA_OK) logw("request-sync on stream %d: %d", i, st);
	}
	AMediaFormat_delete(f);
}

#endif

static int gone(int conn, session *s) {
	struct pollfd p = {.fd = conn, .events = POLLIN};
	if (poll(&p, 1, 0) <= 0) return 0;
	if (p.revents & (POLLHUP | POLLERR)) return 1;
	char c;
	if (recv(conn, &c, 1, MSG_DONTWAIT) <= 0) return 1;
	if (c == ASK_PARAMS) {
		uint32_t n = 0;
		if (read_full(conn, &n, sizeof n) < 0 || n > MAX_PARAMS) return 1;
		char *extra = calloc(1, n + 1);
		if (read_full(conn, extra, n) < 0) {
			free(extra);
			return 1;
		}
		if (s->c2) {
			char *all = merged(s->extra ? s->extra : "", extra);
			free(s->extra);
			s->extra = all;
			cam2_apply(s->c2, s->extra);
		} else if (s->cam) {
			apply(s, extra);
		}
		free(extra);
		return 0;
	}
	if (c == ASK_WANT) {
		unsigned char want;
		if (read_full(conn, &want, 1) < 0) return 1;
		int gained = want & ~s->want;
		s->want = want & (WANT_MAIN | WANT_SUB);
		if (gained) request_key(s);
		return 0;
	}
	if (c == ASK_OWN) {
		uint32_t own[OWN_WORDS];
		if (read_full(conn, own, sizeof own) < 0 || own[0] > OWN_MOST || own[1] > OWN_MOST || !own[0] != !own[1] || own[2] > 3)
			return 1;
		memcpy(s->own, own, sizeof own);
		if (s->turn) turn_own(s->turn, (int)own[0], (int)own[1], (int)own[2]);
		return 0;
	}
	if (c == ASK_STILL) s->still = 1;
	if (c == ASK_KEY) request_key(s);
	return 0;
}

static int send_still(int conn, session *s, unsigned char *rgba) {
	s->still = 0;
	size_t n = rgba ? (size_t)s->w * s->h * 4 : 0;
	if (!rgba) logw("still: nothing to read back");
	uint32_t head[FRAME_WORDS] = {(uint32_t)n, FRAME_STILL, s->w, s->h};
	struct iovec iov[2] = {{head, sizeof head}, {rgba, n}};
	int err = send_all(conn, iov, rgba ? 2 : 1, sizeof head + n);
	free(rgba);
	return err;
}

static int send_own(int conn, session *s, const unsigned char *rgba) {
	size_t n = (size_t)s->own[0] * s->own[1] * 4;
	uint32_t head[FRAME_WORDS] = {(uint32_t)n, FRAME_OWN, s->own[0], s->own[1]};
	struct iovec iov[2] = {{head, sizeof head}, {(void *)rgba, n}};
	return send_all(conn, iov, 2, sizeof head + n);
}

static int drain(int conn, session *s, int at, int64_t wait, uint64_t *frames) {
	AMediaCodecBufferInfo info;
	ssize_t i = AMediaCodec_dequeueOutputBuffer(s->codec[at], &info, wait);
	if (i < 0) return 0;
	size_t cap = 0;
	uint8_t *buf = AMediaCodec_getOutputBuffer(s->codec[at], i, &cap);
	int err = 0;
	if (buf && info.size > 0) {
		uint32_t flags = at == SUB ? FRAME_SUB : 0;
		if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) flags |= FRAME_CONFIG;
		if (info.flags & 1) flags |= FRAME_KEY;

		uint64_t pts = (uint64_t)info.presentationTimeUs;
		uint32_t head[FRAME_WORDS] = {(uint32_t)info.size, flags, (uint32_t)pts, (uint32_t)(pts >> 32)};
		struct iovec iov[2] = {{head, sizeof head}, {buf + info.offset, (size_t)info.size}};
		err = send_all(conn, iov, 2, sizeof head + (size_t)info.size);
		frames[at]++;
	}
	AMediaCodec_releaseOutputBuffer(s->codec[at], i, false);
	return err;
}

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int idle(int conn, session *s, uint64_t *frames, int resting) {
	for (int i = 0; i < 2; i++)
		if (s->codec[i] && drain(conn, s, i, 0, frames)) return 1;
	struct pollfd p[2] = {{.fd = conn, .events = POLLIN}, {.fd = turn_fd(s->turn), .events = POLLIN}};
	int r = poll(p, resting ? 1 : 2, STALL_MS);
	if (r == 0 && !resting) {
		logw("no camera frame in %d ms", STALL_MS);
		return 1;
	}
	return 0;
}

static int rest(session *s, int resting) {
	if (s->c2) return cam2_rest(s->c2, resting);
	if (s->resting == resting) return 0;
	s->resting = resting;
	if (resting) cam_stop(s->cam);
	else if (cam_start(s->cam) != 0) logw("startPreview after resting");
	return 1;
}

static void stream(int conn, session *s) {
	uint64_t frames[2] = {0, 0};
	int64_t last = now_ms();
	int stale = 0;
	while (!gone(conn, s)) {
		int resting = !s->want && !s->still && !s->own[0];
		if (rest(s, resting)) {
			logi("camera %s", resting ? "rests" : "resumes");
			if (!resting) {
				last = now_ms();
				stale = 1;
			}
		}
		if (!s->want && idle(conn, s, frames, resting)) break;
		if (resting) continue;
		unsigned char *still = NULL;
		const unsigned char *own = NULL;
		int got = turn_frame(s->turn, s->still && !stale ? &still : NULL, stale ? 0 : s->want, stale ? NULL : &own);
		if (got && stale) {
			stale = 0;
			last = now_ms();
			continue;
		}
		if (got) last = now_ms();
		else if (now_ms() - last > STALL_MS) {
			logw("no camera frame in %d ms", STALL_MS);
			break;
		}
		if (got && s->still && send_still(conn, s, still)) break;
		if (own && send_own(conn, s, own)) break;
		if ((s->want & WANT_MAIN) && drain(conn, s, MAIN, DRAIN_US, frames)) break;
		if (s->codec[SUB] && (s->want & WANT_SUB) && drain(conn, s, SUB, DRAIN_US, frames)) break;
	}
	logi("client gone after %llu main and %llu sub frames", (unsigned long long)frames[MAIN],
		(unsigned long long)frames[SUB]);
}

static int card_encoder(session *s, int at, uint32_t w, uint32_t h, uint32_t bitrate, uint32_t keyframe) {
	if (open_encoder(s, at, w, h, CARD_FPS, bitrate, keyframe, COLOR_FORMAT_YUV420SP) == OK) return OK;
	if (s->codec[at]) AMediaCodec_delete(s->codec[at]);
	s->codec[at] = NULL;
	return open_encoder(s, at, w, h, CARD_FPS, bitrate, keyframe, COLOR_FORMAT_YUV420P);
}

static void feed(session *s, int at, int64_t us) {
	ssize_t i = AMediaCodec_dequeueInputBuffer(s->codec[at], 0);
	if (i < 0) return;
	size_t cap = 0, stride = s->cw[at], rows = s->ch[at];
	uint8_t *buf = AMediaCodec_getInputBuffer(s->codec[at], (size_t)i, &cap);
#if __ANDROID_API__ >= 28
	AMediaFormat *f = AMediaCodec_getInputFormat(s->codec[at]);
	int32_t v;
	if (f) {
		if (AMediaFormat_getInt32(f, "stride", &v) && v >= (int32_t)stride) stride = (size_t)v;
		if (AMediaFormat_getInt32(f, "slice-height", &v) && v >= (int32_t)rows) rows = (size_t)v;
		AMediaFormat_delete(f);
	}
#endif
	size_t size = stride * rows * 3 / 2;
	if (!buf || cap < size) {
		logw("card: input buffer %zu bytes, want %zu", cap, size);
		AMediaCodec_queueInputBuffer(s->codec[at], (size_t)i, 0, 0, (uint64_t)us, 0);
		return;
	}
	const uint8_t *y = s->card[at];
	for (size_t r = 0; r < rows; r++) {
		uint8_t *line = buf + r * stride;
		if (r < s->ch[at]) {
			memcpy(line, y + r * s->cw[at], s->cw[at]);
			memset(line + s->cw[at], y[r * s->cw[at]], stride - s->cw[at]);
		} else {
			memset(line, y[0], stride);
		}
	}
	memset(buf + stride * rows, 128, stride * rows / 2);
	AMediaCodec_queueInputBuffer(s->codec[at], (size_t)i, 0, size, (uint64_t)us, 0);
}

static void card_stream(int conn, session *s) {
	uint64_t frames[2] = {0, 0};
	int64_t next = 0;
	while (!gone(conn, s)) {
		int64_t now = now_ms();
		if (now >= next) {
			for (int i = 0; i < 2; i++)
				if (s->codec[i]) feed(s, i, now * 1000);
			next = now + CARD_MS;
		}
		int64_t wait = (next - now_ms()) * 1000 / (s->codec[SUB] ? 2 : 1);
		if (wait < 0) wait = 0;
		if (drain(conn, s, MAIN, wait, frames)) break;
		if (s->codec[SUB] && drain(conn, s, SUB, wait, frames)) break;
	}
	logi("card client gone after %llu main and %llu sub frames", (unsigned long long)frames[MAIN],
		(unsigned long long)frames[SUB]);
}

static pthread_mutex_t camera_mu = PTHREAD_MUTEX_INITIALIZER;

static int read_card(int conn, session *s, int at, uint32_t w, uint32_t h) {
	s->cw[at] = w;
	s->ch[at] = h;
	s->card[at] = malloc((size_t)w * h);
	return s->card[at] ? read_full(conn, s->card[at], (size_t)w * h) : -1;
}

static void serve(int conn) {
	uint32_t req[OPEN_WORDS];
	if (read_full(conn, req, sizeof req) < 0 || req[0] != MAGIC) return;

	uint32_t w = req[2], h = req[3], fps = req[4], bitrate = req[5], keyframe = req[6];
	uint32_t sw = req[7], sh = req[8], sbitrate = req[9], quarters = req[10], mode = req[11], profile = req[12];
	uint32_t st = OK;
	session s = {.want = WANT_MAIN | WANT_SUB, .profile = profile};
	uint32_t n = 0;
	int locked = 0;
	if (req[1] == VERSION) {
		if (read_full(conn, &n, sizeof n) < 0 || n > MAX_PARAMS) return;
		s.extra = calloc(1, n + 1);
		if (read_full(conn, s.extra, n) < 0) {
			free(s.extra);
			return;
		}
	}
	if (req[1] != VERSION) st = ERR_VERSION;
	else if (!w || !h || !fps || !bitrate || w > 4096 || h > 4096 || fps > 120) st = ERR_ARGS;
	else if (sw && (!sh || !sbitrate || sw > 4096 || sh > 4096)) st = ERR_ARGS;
	else if (profile != AVC_PROFILE_BASELINE && profile != AVC_PROFILE_HIGH) st = ERR_ARGS;
	s.w = w;
	s.h = h;
	if (st == OK && mode == MODE_CARD) {
		if (read_card(conn, &s, MAIN, w, h) < 0 || (sw && read_card(conn, &s, SUB, sw, sh) < 0)) {
			close_session(&s);
			free(s.extra);
			return;
		}
		uint32_t key = keyframe ? keyframe : 1;
		st = (uint32_t)card_encoder(&s, MAIN, w, h, bitrate, key);
		if (st == OK && sw) st = (uint32_t)card_encoder(&s, SUB, sw, sh, sbitrate, key);
	} else if (st == OK) {
		pthread_mutex_lock(&camera_mu);
		locked = 1;
		st = (uint32_t)open_encoder(&s, MAIN, w, h, fps, bitrate, keyframe ? keyframe : 1, COLOR_FORMAT_SURFACE);
		if (st == OK && sw)
			st = (uint32_t)open_encoder(&s, SUB, sw, sh, fps, sbitrate, keyframe ? keyframe : 1, COLOR_FORMAT_SURFACE);
		if (st == OK) st = (uint32_t)open_camera(&s, w, h, fps, sw, sh, quarters);
	}

	uint32_t reply[REPLY_WORDS] = {st, w, h, fps};
	struct iovec iov = {reply, sizeof reply};
	if (send_all(conn, &iov, 1, sizeof reply) == 0 && st == OK && mode == MODE_CARD) {
		logi("card %ux%u, sub %ux%u", w, h, sw, sh);
		card_stream(conn, &s);
	} else if (st == OK && s.codec[MAIN]) {
		logi("streaming %ux%u@%u at %u bps, sub %ux%u at %u bps, turn %d", w, h, fps, bitrate, sw, sh, sbitrate,
			(int)quarters);
		stream(conn, &s);
	} else if (st != OK) {
		logw("open %ux%u@%u failed: %u", w, h, fps, st);
	}
	close_session(&s);
	if (locked) pthread_mutex_unlock(&camera_mu);
	free(s.extra);
}

static void *serving(void *arg) {
	int conn = (int)(intptr_t)arg;
	serve(conn);
	close(conn);
	return NULL;
}

static int listener(void) {
	const char *env = getenv("ANDROID_SOCKET_" SOCKET_NAME);
	if (env) return atoi(env);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	strncpy(addr.sun_path, SOCKET_PATH, sizeof addr.sun_path - 1);
	unlink(SOCKET_PATH);
	if (bind(s, (struct sockaddr *)&addr, sizeof addr) < 0) return -1;
	chmod(SOCKET_PATH, 0666);
	return s;
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	int lsock = listener();
	if (lsock < 0 || listen(lsock, 2) < 0) {
		logw("socket %s: %s", SOCKET_PATH, strerror(errno));
		return 1;
	}
	void *ps = NULL;
	ps_self(&ps);
	ps_start_pool(ps);
	logi("ready on %s", SOCKET_PATH);
	for (;;) {
		int conn = accept(lsock, NULL, NULL);
		if (conn < 0) continue;
		pthread_t t;
		if (pthread_create(&t, NULL, serving, (void *)(intptr_t)conn) != 0) {
			close(conn);
			continue;
		}
		pthread_detach(t);
	}
}
