/* psprecomp -- C wrapper around MaiAT3PlusDecoder (LGPL v2.1). */

#include "atrac3plus_dec.h"
#include "MaiAT3PlusFrameDecoder.h"

extern "C" {

void *psp_at3p_create(void) {
    return new MaiAT3PlusFrameDecoder();
}

void psp_at3p_destroy(void *ctx) {
    if (ctx) {
        delete static_cast<MaiAT3PlusFrameDecoder *>(ctx);
    }
}

int psp_at3p_decode(void *ctx, const uint8_t *in_frame, int in_bytes,
                    int *out_channels, const int16_t **out_pcm) {
    if (!ctx || !in_frame || in_bytes <= 0) return -1;
    MaiAT3PlusFrameDecoder *dec = static_cast<MaiAT3PlusFrameDecoder *>(ctx);
    Mai_I32 ch = 0;
    Mai_I16 *pcm = nullptr;
    Mai_Status st = dec->decodeFrame(
        const_cast<Mai_I8 *>(reinterpret_cast<const Mai_I8 *>(in_frame)),
        static_cast<Mai_I32>(in_bytes), &ch, &pcm);
    if (st != 0 || !pcm || ch <= 0) return -1;
    if (out_channels) *out_channels = static_cast<int>(ch);
    if (out_pcm) *out_pcm = reinterpret_cast<const int16_t *>(pcm);
    return 0;
}

}
