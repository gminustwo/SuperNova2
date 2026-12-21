#pragma once
#include <stdbool.h>
#include <stdint.h>
void jdsp_boot(const char *exefs);
void jdsp_stock_meter(const short *s, unsigned frames, unsigned channels);
bool jdsp_active(void);
const char *jdsp_profile_name(void);
int jdsp_channels(void);
void jdsp_report(void);
bool jdsp_stock_low(void);
typedef enum { JDSP_ROUTE_STOCK, JDSP_ROUTE_DIRECT, JDSP_ROUTE_MOVIE } JdspRoute;
JdspRoute jdsp_shadow(uint64_t end, volatile bool *quit);
bool jdsp_low_latency(void);
bool jdsp_movie_source(void);
void jdsp_movie_video(bool start);
void jdsp_movie_hold(bool start);
uint64_t jdsp_delivered(void);
void jdsp_movie_meter(const short *s, unsigned frames, unsigned channels, bool queued);
uint32_t rt_jdsp_low(void);
