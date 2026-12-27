// Private interface. Only the Windows runtime owns the endpoint.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef unsigned (*JdspFill)(float *, unsigned, unsigned, uint64_t);
int jdsp_open(JdspFill fill, unsigned *format);
void jdsp_start(void);
void jdsp_cancel(void);
void jdsp_device_lost(unsigned error);
void jdsp_late(void);
void jdsp_device_timing(unsigned us, double estimated);
#ifdef __cplusplus
}
#endif
