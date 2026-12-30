#include <android/native_window.h>

typedef struct turner turner;

turner *turn_open(ANativeWindow *main, int mw, int mh, ANativeWindow *sub, int sw, int sh, int cw, int ch, int quarters,
	void **camera);
int turn_frame(turner *t, unsigned char **still, int want, const unsigned char **own);
void turn_own(turner *t, int w, int h, int orientation);
int turn_fd(turner *t);
void turn_close(turner *t);
