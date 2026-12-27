#include <assert.h>
#include <stdio.h>
#include "profiles.h"

int main(void) {
    V32History h = {0};
    Choice c = {0};
    int16_t in[324] = {0}, out[80];
    assert(music_table(AUDIO_QUALITY_CLASSIC) == lut32);
    assert(music_table(AUDIO_QUALITY_ADAPTIVE) == neutral_lut);
    assert(music_table(AUDIO_QUALITY_CLARITY) == selective_lut);
    assert(adaptive_voice(&h, &c, 1, 4096, 0, 80, 1, 0, in, out) && c.route == Pending);
    in[4] = 1234;
    assert(adaptive_voice(&h, &c, 2, 4096, 0, 80, 0, 0, in, out) && c.route == Character);
    assert(adaptive_voice(&h, &c, 3, 4096, 0, 80, 1, 1, in, out) && c.route == Stream);
    assert(adaptive_voice(&h, &c, 4, 8192, 0, 160, 0, 0, in, out) && c.route == Stream);
    assert(adaptive_voice(&h, &c, 5, 4096, 0, 80, 1, 0, in, out) && c.route == Character);
    assert(adaptive_voice(&h, &c, 6, 4096, 0, 80, 1, 1, in, out) && c.route == Stream);
    assert(adaptive_voice(&h, &c, 9, 4096, 0, 80, 0, 0, in, out) && c.route == Character);
    assert(!adaptive_voice(&h, &c, 10, 4096, 0, 321, 1, 1, in, out));
    assert(c.route == Character && c.next == 10);
    for (unsigned i = 1; i < sizeof known / sizeof known[0]; i++)
        assert(known[i-1].hash < known[i].hash);
    // A nonzero predecessor means an AFC voice is already in progress.
    // It must not reuse a music decision from the previous owner.
    in[0] = 123;
    assert(adaptive_voice(&h, &c, 10, 4096, 0, 80, 1, 1, in, out) && c.route == Stream);
    assert(adaptive_voice(&h, &c, 11, 4096, 0, 80, 1, 0, in, out) && c.route == Character);
    assert(!identify(in, 0));
    assert(identify(in, 23) == Character);
    puts("PASS: profile selection, catalogue, silence, slot reuse, gap, guards and voice lifetime");
}
