#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "fir_stereo.h"

static uint32_t rng=0x9b391u;
static int16_t rnd(void){rng=rng*1664525u+1013904223u;return (int16_t)(rng>>16);}
int main(void){
    Fir8 a={0}; FirStereo b={0};
    for(unsigned t=0;t<10000;++t){
        short four[320], two[160];float qa[120][4],qb[120][2];
        for(int i=0;i<80;i++){
            four[i*4+1]=two[i*2]=rnd();four[i*4]=two[i*2+1]=rnd();four[i*4+2]=rnd();four[i*4+3]=rnd();
        }
        tick8(&a,four,qa);tick_stereo(&b,two,qb);
        for(int i=0;i<120;i++){
            assert(!memcmp(qa[i],qb[i],2*sizeof(float)));
        }
    }
    puts("PASS: 10000 ticks, 1200000 stereo frames, 2400000 bit-identical FL/FR values");
}
