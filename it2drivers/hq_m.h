#pragma once

#include <stdint.h>
#include "../it_structs.h"

#define RAMPSPEED 8 /* slightly faster than SB16 MMX driver */

#define SINC_WIDTH 8
#define SINC_WIDTH_BITS 3 /* log2(SINC_WIDTH) */
#define SINC_PHASES 4096
#define SINC_PHASES_BITS 12 /* log2(SINC_PHASES) */
#define SINC_CUTOFF 0.97
#define SINC_KAISER_BETA 10.4

#define SINC_FSHIFT (32-SINC_PHASES_BITS)

typedef void (*MixFunc_t)(slaveChn_t *sc, float *fMixBufPtr, int32_t numSamples);

extern const MixFunc_t HQ_MixFunctionTables[16];
