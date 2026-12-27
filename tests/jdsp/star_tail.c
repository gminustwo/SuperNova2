// Standalone test, no game data required.
#include <assert.h>
#include "../../runtime/jdsp/star_tail.h"

static void play(int cut, int swap) {
    star_state.next = 0;
    for (int k = StarFirst; k < StarEnd + 1; k++) {
        float block[120][4], original[120][4];
        for (int i = 0; i < 120; i++) {
            for (int c = 0; c < 2; c++)
                block[i][c] = k >= cut || k == StarEnd ? 0 : star_reference[k - StarFirst].x[i][c ^ swap] * 0.5f;
            block[i][2] = 23;
            block[i][3] = -17;
        }
        memcpy(original, block, sizeof block);
        star_tail(block);
        if (k < cut || k == StarEnd || swap || !star_state.ready)
            assert(!memcmp(original, block, sizeof block));
        else
            for (int i = 0; i < 120; i++) {
                assert(block[i][2] == 23 && block[i][3] == -17);
                for (int c = 0; c < 2; c++)
                    assert(fabsf(block[i][c] - star_reference[k - StarFirst].x[i][c] * 0.5f) < 0.001f);
            }
    }
}

int main(void) {
    for (int k = StarFirst; k < StarEnd; k++) {
        StarRef *r = &star_reference[k - StarFirst];
        for (int i = 0; i < 120; i++)
            for (int c = 0; c < 2; c++) {
                float x = (float)((i * (17 + c * 22) + k * 13) % 127 - 63);
                r->x[i][c] = x;
                r->energy[c] += x * x;
            }
    }
    play(2699, 0);
    star_state.ready = 1;
    play(2699, 1);
    play(StarEnd, 0);
    play(2699, 0);
    play(2702, 0);
    puts("PASS: missing bank, channel mismatch, intact jingle, early cuts, rear isolation and rearming");
}
