#ifndef SH2_CRI_ADX_H
#define SH2_CRI_ADX_H

#include <stdint.h>

/* Mixes all active native CRI ADX/AIXP/AFS streams into interleaved stereo float32 out[frames*2] at 44100 Hz. */
void cri_adx_mix(float *out, int frames);

/* Cleanly stops all streams and tears down the background decoder thread. */
void cri_adx_shutdown(void);

/* Returns 1 if native CRI ADX is active (default: 1, unless SH2_LEGACY_ADX=1 is set). */
int cri_adx_enabled(void);

/* Helper for ee.c's existing sub_0055E570 override */
void cri_adxf_get_pt_stat(void);

#endif
