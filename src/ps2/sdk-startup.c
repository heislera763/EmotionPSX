#include <ps2sdkapi.h>

/* The runner uses EE kernel threads. Newlib retains its SDK semaphore locks. */
PS2_DISABLE_AUTOSTART_PTHREAD()
