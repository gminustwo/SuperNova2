#ifndef JDSP_TAP32_CORE_H
#define JDSP_TAP32_CORE_H
#include <stdint.h>
#include <string.h>
#include "kernel32.inc"

/* Independent 32-tap fractional-delay design targeting measured phase-RMS
   magnitude of Nintendo's original 4-tap kernel. All arithmetic on decoded
   source samples; original Q12 pitch clock and decoder state remain intact. */
typedef struct { uint32_t next; int16_t prev[32]; } V32History;

static inline void v32_banks(uint32_t pitch, unsigned *bank, double *blend) {
    if(pitch <= 4096u){ *bank=0; *blend=0; return; }
    /* Nyquist in source cycles = 2048 / pitch. 19 banks spaced 1/48.
       Compute exact rational index before division, avoiding a bank-index
       rounding jump and never indexing outside bank 18. */
    const uint32_t z=24u*(pitch-4096u);
    unsigned j=z/pitch;
    if(j>=18u){*bank=17u;*blend=1.0;return;}
    *bank=j; *blend=(double)(z-j*pitch)/(double)pitch;
}

// This range is already bounded to S16. Keep ties-to-even on hosts
// whose C runtime has no roundeven symbol, independent of the FP mode.
static inline int v32_round(double x) {
    int t = (int)x;
    double f = __builtin_fabs(x - t);
    return t + ((f > 0.5 || (f == 0.5 && (t & 1))) ? (x < 0 ? -1 : 1) : 0);
}

static inline int v32_render_using(V32History *h, uint32_t tick, uint32_t pitch,
                            uint32_t phase, uint32_t len, int restart,
                            const int16_t *in, int16_t *out, const float table[19][512][32]) {
    if (!pitch || pitch >= 16384u || phase >= 4096u || len > 320u ||
        len != ((phase + pitch*80u) >> 12) || !in || !out) return 0;
    const int reset=h->next!=tick || restart || memcmp(h->prev+28,in,8)!=0;
    int16_t src[352], dst[80];
    if(reset){memset(h->prev,0,sizeof h->prev);memcpy(h->prev+28,in,8);}
    memcpy(src,h->prev,sizeof h->prev);
    memcpy(src+32,in+4,len*2u);
    unsigned bank; double blend; v32_banks(pitch,&bank,&blend);
    for(unsigned i=0;i<80;i++){
        uint32_t p=phase+pitch*i;
        unsigned frac=(p&4095u)>>2, mirror=frac>=512u;
        if(mirror)frac=1023u-frac;
        const float *a=table[bank][frac], *b=table[bank+1][frac];
        const int16_t *s=src+(p>>12);
        double y=0,z=0;
        if(!mirror){
            if(blend==0){for(unsigned j=0;j<32;j++)y+=(double)s[j]*a[j];}
            else {for(unsigned j=0;j<32;j++){y+=(double)s[j]*a[j];z+=(double)s[j]*b[j];}}
        }else{
            if(blend==0){for(unsigned j=0;j<32;j++)y+=(double)s[31-j]*a[j];}
            else {for(unsigned j=0;j<32;j++){y+=(double)s[31-j]*a[j];z+=(double)s[31-j]*b[j];}}
        }
        if(blend!=0)y+=(z-y)*blend;
        dst[i]=y>32767.0?32767:y< -32768.0?-32768:(int16_t)v32_round(y);
    }
    memcpy(h->prev,src+len,sizeof h->prev);
    h->next=tick+1u; memcpy(out,dst,sizeof dst);
    return 1+reset;
}
static inline int v32_render(V32History *h, uint32_t tick, uint32_t pitch, uint32_t phase,
                            uint32_t len, int restart, const int16_t *in, int16_t *out) {
    return v32_render_using(h, tick, pitch, phase, len, restart, in, out, lut32);
}
#endif
