#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "tap32_core.h"
static unsigned rnd=1234;
static unsigned next(void){rnd=rnd*1664525u+1013904223u;return rnd;}
/* Reference keeps a separate chronological history, uses a precombined bank
   coefficient for each source tap and independently computes integer positions. */
static void ref(V32History*h,unsigned tick,unsigned pitch,unsigned phase,unsigned len,int restart,const int16_t*in,int16_t*out){
 int16_t src[352];
 if(h->next!=tick||restart||memcmp(h->prev+28,in,8)){
  memset(h->prev,0,sizeof h->prev);memcpy(h->prev+28,in,8);
 }
 memcpy(src,h->prev,64);memcpy(src+32,in+4,len*2);memcpy(h->prev,src+len,64);h->next=tick+1;
 double f=pitch<=4096?0:24.0-98304.0/pitch;
 unsigned b=(unsigned)f; if(b>17)b=17;f-=b;
 for(int i=0;i<80;i++){
  unsigned pos=phase+pitch*i,ix=pos/4096,ph=(pos%4096)/4;
  int mirror=ph>511;unsigned ph2=mirror?1023-ph:ph;
  long double y=0;
  for(int j=0;j<32;j++){
   unsigned k=mirror?31-j:j;
   long double co=(1-f)*(long double)lut32[b][ph2][k]+f*(long double)lut32[b+1][ph2][k];
   y+=src[ix+j]*co;
  }
  out[i]=y>32767?32767:y< -32768?-32768:(int16_t)nearbyintl(y);
 }
}
static void cases(void){
 V32History a={0},b={0};unsigned reset=0,steps=40000,banks[19]={0},diffs=0;
 unsigned tick=0,phase=0;
 for(unsigned k=0;k<steps;k++){
  unsigned pitch=1+next()%16383;int restart=k%239==0; if(k%541==0)tick++;
  if(k%157==0)pitch=1; if(k%157==1)pitch=16383; if(k%157==2)pitch=4096; if(k%157==3)pitch=4097;
  unsigned len=(phase+pitch*80u)>>12;
  int16_t in[324],x[80],y[80];memcpy(in,a.prev+28,8);
  if(k%113==0)in[0]^=123;
  for(unsigned i=4;i<4+len;i++)in[i]=(int16_t)(next()>>16);
  int r=v32_render(&a,tick,pitch,phase,len,restart,in,x);assert(r>0);
  ref(&b,tick,pitch,phase,len,restart,in,y);
  assert(!memcmp(&a,&b,sizeof a));for(int i=0;i<80;i++){assert(abs((int)x[i]-y[i])<=1);diffs+=(x[i]!=y[i]);}
  reset+=(r==2);unsigned bank;double mix;v32_banks(pitch,&bank,&mix);banks[bank]++;assert(bank<=17&&mix>=0&&mix<=1);
  phase=(phase+pitch*80u)&4095u;tick++;
 }
 // Guard failure must not change memory or history.
 V32History z=a;int16_t in[324]={0},x[80]={0},zero[80]={0};
 assert(!v32_render(&a,0,0,0,0,0,in,x));
 assert(!v32_render(&a,0,16384,0,320,0,in,x));
 assert(!v32_render(&a,0,4092,4096,80,0,in,x));
 assert(!v32_render(&a,0,4092,0,320,0,in,x));
 assert(!v32_render(&a,0,4092,0,79,0,NULL,x));
 assert(!memcmp(&a,&z,sizeof a)&&!memcmp(x,zero,sizeof x));
 // Constant DC after history warmup, across all reachable bank pairs.
 memset(&a,0,sizeof a);for(int i=0;i<324;i++)in[i]=12345;
 for(unsigned pitch=2000;pitch<=16383;pitch+=137){
  unsigned len=(pitch*80u)>>12;
  for(unsigned t=0;t<40;t++){assert(v32_render(&a,t,pitch,0,len,t==0,in,x));}
  for(int i=0;i<80;i++)assert(x[i]==12345);
 }
 // Exhaust all Q12 pitches and all phase selectors; no bank overflow.
 for(unsigned pitch=1;pitch<16384;pitch++){
  unsigned bank;double mix;v32_banks(pitch,&bank,&mix);assert(bank<=17&&mix>=0&&mix<=1);
 }
 for(int i=0;i<18;i++)assert(banks[i]>0);
 printf("PASS %u ticks / %u samples vs independent long-double reference; %u rounding differences of at most 1 S16 step, %u history resets; all bank pairs, guard and DC checks.\n",steps,steps*80,diffs,reset);
}
static volatile int sink;
static void bench(void){
 V32History h[64]={0}; int16_t in[324],out[80];for(int i=0;i<324;i++)in[i]=(int16_t)(next()>>16);
 for(unsigned mode=0;mode<2;mode++){
  clock_t start=clock();unsigned n=2000;
  for(unsigned k=0;k<n;k++)for(unsigned j=0;j<64;j++){
   unsigned pitch=mode?4097+(j*191)%12286:1024+(j*43)%3073,phase=(k*123u+j*17)&4095,len=(phase+pitch*80u)>>12;
   memcpy(in,h[j].prev+28,8);v32_render(h+j,k,pitch,phase,len,k==0,in,out);sink+=out[j];
  }
  printf("64 voices x 80 samples, %s: %.3f us/tick (local CPU only)\n",mode?"two-bank":"base-bank",(clock()-start)*1e6/CLOCKS_PER_SEC/n);
 }
}
int main(int argc,char**argv){cases();if(argc>1)bench();return 0;}
