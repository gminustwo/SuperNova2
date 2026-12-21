#include "settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

// Exercise the real INI reader and writer without controllers or the UI.
void rt_log(const char *fmt, ...) {}
bool bind_settings_load(const char *key, const char *val) { return false; }
void bind_settings_save(void (*put)(void *ctx, const char *fmt, ...), void *ctx) {}
int main(void) {
    if (!getenv("LARECOMP_SETTINGS")) return 2;
    settings_load();
    printf("%d %d %d\n",g_settings.audio_quality,g_settings.low_latency_audio,g_settings.speakers);
    settings_save();
}
