/* psprecomp -- C wrapper around MaiAT3PlusDecoder (LGPL v2.1). */
#ifndef PSPRECOMP_ATRAC3PLUS_DEC_H
#define PSPRECOMP_ATRAC3PLUS_DEC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void *psp_at3p_create(void);
void  psp_at3p_destroy(void *ctx);

/* Decode one ATRAC3+ frame into 2048 PCM16 samples per channel.
 * Returns 0 on success, non-zero on error. */
int psp_at3p_decode(void *ctx, const uint8_t *in_frame, int in_bytes,
                    int *out_channels, const int16_t **out_pcm);

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_ATRAC3PLUS_DEC_H */
