// Input per Nintendo tick, signed PCM [FR,FL,SL,SR].  D is in source frames.
// The current window contains only the last 2D source frames and this tick.
// Phase 0 is an exact copy.  The 2/3 and 1/3 phase filters are time reversals.
#include "coeff8.h"
typedef double Lane8 __attribute__((vector_size(32)));
typedef struct { Lane8 history[2*D8+80]; } Fir8;
static inline void tick8(Fir8 *s,const short *bus,float out[120][4]){
 Lane8 *x=s->history;
 for(int i=0;i<80;i++,bus+=4)x[2*D8+i]=(Lane8){bus[1],bus[0],bus[2],bus[3]};
 for(int i=0;i<40;i++){
  Lane8 h={0},k={0};
  for(int j=0;j<2*D8;j++){
   h+=x[i*2+1+j]*coef8[2*D8-1-j];
   k+=x[i*2+2+j]*coef8[j];
  }
  for(int c=0;c<4;c++){
   out[3*i][c]=(float)x[i*2+D8][c];
   out[3*i+1][c]=(float)h[c];
   out[3*i+2][c]=(float)k[c];
  }
 }
 __builtin_memmove(x,x+80,2*D8*sizeof(*x));
}
