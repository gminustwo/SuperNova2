/* Portable stereo extension of the verified JDSP48 final 3:2 FIR.
 * Input is an already verified native stereo mix [FL,FR], signed PCM16.
 * Does not invent a downmix from the four-channel Nintendo mix.
 * Keep exact coefficients, arithmetic order and filter delay (36 source frames).
 */
#ifndef SMG1_FIR_STEREO_H
#define SMG1_FIR_STEREO_H
#include "fir8.h"
typedef double Lane2 __attribute__((vector_size(16)));
typedef struct { Lane2 history[2*D8+80]; } FirStereo;
static inline void tick_stereo(FirStereo *s, const short *bus, float out[120][2]) {
    Lane2 *x = s->history;
    for (int i=0; i<80; ++i, bus+=2) x[2*D8+i] = (Lane2){bus[0],bus[1]};
    for (int i=0; i<40; ++i) {
        Lane2 h={0},k={0};
        for (int j=0;j<2*D8;++j) {
            h += x[i*2+1+j]*coef8[2*D8-1-j];
            k += x[i*2+2+j]*coef8[j];
        }
        for (int c=0;c<2;++c) {
            out[3*i][c] = (float)x[i*2+D8][c];
            out[3*i+1][c] = (float)h[c];
            out[3*i+2][c] = (float)k[c];
        }
    }
    __builtin_memmove(x,x+80,2*D8*sizeof(*x));
}
#endif
