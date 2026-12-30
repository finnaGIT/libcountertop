#ifndef COUNTERTOP_INTAKE_H
#define COUNTERTOP_INTAKE_H

#include <stdint.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct intake intake;
typedef struct readable readable;

// The camera end is an ANativeWindow from Android 8 and an IGraphicBufferProducer before it.
intake *intake_open(EGLDisplay dpy, int w, int h, int wake, void **camera);
int intake_next(intake *in, GLuint *tex, int64_t *ns);
void intake_done(intake *in);
void intake_close(intake *in);

readable *readable_open(int w, int h);
EGLClientBuffer readable_client(readable *b);
const unsigned char *readable_lock(readable *b, int *stride);
void readable_unlock(readable *b);
void readable_close(readable *b);

#if __ANDROID_API__ < 26
ANativeWindow *producer_window(void *producer);
#endif

#ifdef __cplusplus
}
#endif

#endif
