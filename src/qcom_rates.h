#pragma once
#include "qcom_lpass_proto.h"
#include "qcom_spk_eq.h"
#include "qcom_fir.inc"

/* CS35L43 fs_rates, pll_refclk and fs_mon tables. Stereo S16 I2S uses
 * 32 BCLK cycles per frame. These values are not speaker calibration data. */
typedef struct { uint32_t bclk, pll, fs, monitor; } QAUD_CLOCK;
static inline QAUD_CLOCK qaud_clock(uint32_t rate) {
    static const QAUD_CLOCK clocks[] = {
        {1536000, 0x1b, 0x03, 71 | (115 << 12)},
        {1411200, 0x19, 0x0b, 77 | (125 << 12)},
        {3072000, 0x21, 0x04, 36 | (60 << 12)}
    };
    return clocks[rate == 44100 ? 1 : rate == 96000 ? 2 : 0];
}

/* Keep 96 prior frames across 10 ms packets. 441*160/147 and 960/2 are
 * both exactly 480 frames. Index zero of src is the first current frame. */
static inline void qaud_to_48k(int16_t *dst, const int16_t *src,
                               const int16_t *history, uint32_t rate) {
    for (int i = 0; i < 480; ++i) {
        int base = rate == 44100 ? i*147/160 : i*2;
        int n = rate == 44100 ? 48 : 96;
        const int16_t *coeff = rate == 44100 ? fir441[i*147%160] : fir960[0];
        int64_t l = 16384, r = 16384;
        for (int k = 0; k < n; ++k) {
            int x = base - k;
            const int16_t *p = x < 0 ? history + (96+x)*2 : src + x*2;
            l += (int64_t)p[0]*coeff[k];
            r += (int64_t)p[1]*coeff[k];
        }
        l >>= 15; r >>= 15;
        dst[2*i] = (int16_t)(l < -32768 ? -32768 : l > 32767 ? 32767 : l);
        dst[2*i+1] = (int16_t)(r < -32768 ? -32768 : r > 32767 ? 32767 : r);
    }
}

/* Remap the host EQ, never the factory speaker model. Substitute
 * z^-1 -> (r+z^-1)/(1+r*z^-1) with r=(48000-Fs)/(48000+Fs).
 * Bound all products by reducing the rational factors before multiplying. */
static inline int qaud_remap_eq(QCOMAUD_SPK_EQ_BLOB *eq, uint32_t rate) {
    if (rate == 48000U) return 1;
    if (!qcomaud_render_rate(rate) || !qcomaud_spk_eq_validate_blob(eq)) return 0;
    const int64_t a = rate == 44100U ? 13 : -1, b = rate == 44100U ? 307 : 3;
    const int64_t aa = a*a, bb = b*b, ab = a*b, one = QCOMAUD_SPK_EQ_QONE;
    /* Parallel enhancement banks have fixed 48 kHz coefficients. */
    eq->flags &= QCOMAUD_SPK_EQ_FLAG_SOFTCLIP;
    for (uint32_t i=0; i<eq->num_stages; ++i) {
        QCOMAUD_BIQUAD_Q27 *c = &eq->stages[i];
        int64_t x=c->b0, y=c->b1, z=c->b2, u=c->ma1, v=c->ma2;
        int64_t d = one*bb-u*ab-v*aa;
        if (d <= 0) return 0;
        int64_t p[5] = {x*bb+y*ab+z*aa, 2*ab*(x+z)+y*(aa+bb), x*aa+y*ab+z*bb,
                        u*(aa+bb)+2*ab*(v-one), u*ab+v*bb-one*aa};
        for (int j=0; j<5; ++j) {
            /* Divide the integer part first. The remainder is bounded by
             * d, so split the Q27 fraction into Q14 and Q13 steps. */
            int64_t q = p[j]/d, f = (p[j]%d)*16384;
            p[j] = q*one + (f/d)*8192 + (f%d)*8192/d;
            if (p[j] < -15*one || p[j] > 15*one) return 0;
        }
        c->b0=(int32_t)p[0]; c->b1=(int32_t)p[1]; c->b2=(int32_t)p[2];
        c->ma1=(int32_t)p[3]; c->ma2=(int32_t)p[4];
    }
    return qcomaud_spk_eq_validate_blob(eq);
}
