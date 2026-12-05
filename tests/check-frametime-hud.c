#include "frametime-hud.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

int main(void)
{
    struct frametime_hud hud = {0};
    frametime_sample(&hud, 0);
    assert(hud.count == 0);
    const unsigned ms = 294912;
    frametime_sample(&hud, 70 * ms);
    assert(!strcmp(hud.text, "FPS 14.3  MIN 14.3  MAX 14.3"));
    for (unsigned i = 1; i < 60; ++i) frametime_sample(&hud, 10 * ms);
    assert(!strcmp(hud.text, "FPS 90.9  MIN 14.3  MAX 100.0"));
    for (unsigned i = 0; i < 15; ++i) frametime_sample(&hud, 10 * ms);
    assert(!strcmp(hud.text, "FPS 100.0  MIN 100.0  MAX 100.0"));
    unsigned revision = hud.revision;
    for (unsigned i = 0; i < 60; ++i) frametime_sample(&hud, 10 * ms);
    assert(hud.revision == revision);
    for (unsigned i = 0; i < 60; ++i) frametime_sample(&hud, UINT32_MAX);
    assert(!strcmp(hud.text, "FPS 0.1  MIN 0.1  MAX 0.1"));
    for (unsigned i = 0; i < 60; ++i) frametime_sample(&hud, 1);
    assert(!strcmp(hud.text, "FPS 294912000.0  MIN 294912000.0  MAX 294912000.0"));
    assert(hud.span_count > 0 && hud.span_count <= sizeof hud.spans / sizeof hud.spans[0]);
    for (unsigned i = 0; i < hud.span_count; ++i) {
        assert(hud.spans[i].x + hud.spans[i].width < 240 && hud.spans[i].y < 5);
    }
    puts("Rolling FPS, refresh, extrema, and span bounds passed");
}
