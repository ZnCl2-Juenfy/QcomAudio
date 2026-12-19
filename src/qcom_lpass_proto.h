/*
 * qcom_lpass_proto.h - pure C11 helpers for SHENG (sheng / SM8550) DMIC capture groundwork.
 *
 * Dependency-free: <stdint.h>/<stddef.h> only,
 * every helper validates its inputs and never shifts/multiplies past 32 bits.
 *
 * Sources of truth (see drivers/shengaudio/AUDIO_CAPTURE_GROUND_TRUTH.md for the full evidence):
 *  [FW]   stock ADSP image 03_audio_adsp_haptics/adsp_pil/adsp.mdt (sha256 2b0b805d23cbeaea..) + adsp.bNN:
 *         HWIO block table in segment b09 (parent entry "LPASS" pa 0x06000000 size 0x02000000) and the
 *         static AudioReach module table in segment b33.
 *  [HW]   drivers/shengaudio/qcom_aud_hw.c (#defines used by the working playback path; cross-checked by
 *         tests/c/extract_qcomaud_lpass.py + tests/c/test_qcomaud_lpass.c).
 *  [LNX]  public Linux sources: sound/soc/codecs/lpass-va-macro.c (DMIC clock divider / DMICn_CTL fields,
 *         VA_MACRO_MCLK_FREQ, va_dmic_clk_enable pair refcount), sound/soc/qcom/qdsp6/audioreach.{c,h}
 *         (module / param IDs, codec-DMA active_channels_mask).
 * Anything not traceable to one of these is deliberately absent (see the TODO list in the .md file).
 */
#ifndef QCOMAUD_LPASS_PROTO_H
#define QCOMAUD_LPASS_PROTO_H

#include <stddef.h>
#ifndef _STDINT
#include <stdint.h>
#endif

#if defined(_MSC_VER) && !defined(__cplusplus)
#define QCOMAUD_INLINE static __inline
#else
#define QCOMAUD_INLINE static inline
#endif

/* ---------------------------------------------------------------------------------------------
 * 1. LPASS physical block map  [FW] HWIO table, offsets relative to the "LPASS" parent (0x06000000)
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_LPASS_PA_BASE            0x06000000u
#define QCOMAUD_LPASS_PA_SIZE            0x02000000u

#define QCOMAUD_TX_MACRO_PA              0x06AE0000u  /* LPASS_TX_TX_MACRO           size 0x1000  */
#define QCOMAUD_TX_MACRO_SIZE            0x00001000u
#define QCOMAUD_VA_MACRO_PA              0x06D44000u  /* LPASS_VA_MACRO              size 0x2000  */
#define QCOMAUD_VA_MACRO_SIZE            0x00002000u
#define QCOMAUD_LPAIF_RXTX_PA            0x06B40000u  /* LPASS_RXTX_LPASS_LPAIF_RXTX size 0x2B000 */
#define QCOMAUD_LPAIF_VA_PA              0x06D00000u  /* LPASS_VA_LPAIF_VA           size 0x2B000 */
#define QCOMAUD_LPAIF_SIZE               0x0002B000u
#define QCOMAUD_LPI_TLMM_PA              0x06E80000u  /* LPASS_LPASS_TLMM_CSR        size 0x20000 */
#define QCOMAUD_LPI_TLMM_SIZE            0x00020000u

/* Sub-blocks inside each macro (offsets from the macro base, [FW]) */
#define QCOMAUD_MACRO_CLK_RST_CTRL_OFF   0x0000u      /* size 0x20 (clock gating: never touch from a probe) */
#define QCOMAUD_MACRO_CLK_RST_CTRL_SIZE  0x0020u
#define QCOMAUD_MACRO_TOP_CSR_OFF        0x0080u      /* size 0x80 */
#define QCOMAUD_MACRO_TOP_CSR_SIZE       0x0080u
#define QCOMAUD_MACRO_INP_MUX_OFF        0x0100u      /* size 0x60 */
#define QCOMAUD_MACRO_INP_MUX_SIZE       0x0060u
#define QCOMAUD_MACRO_DEC_OFF            0x0400u      /* CDC_TXn decimator n at 0x400 + n*0x80, size 0x40 */
#define QCOMAUD_MACRO_DEC_STRIDE         0x0080u
#define QCOMAUD_MACRO_DEC_SIZE           0x0040u
#define QCOMAUD_TX_MACRO_NUM_DEC         8u           /* LPASS_TX_CDC_TX0..TX7 */
#define QCOMAUD_VA_MACRO_NUM_DEC         4u           /* LPASS_CDC_TX0..TX3 under LPASS_VA_MACRO */

enum qcomaud_lpass_kind {
    QCOMAUD_BLK_CAPTURE_REG = 1, /* macro TOP_CSR / INP_MUX / decimator registers (future Mode-1 reads) */
    QCOMAUD_BLK_CLOCK       = 2, /* CLK_RST_CTRL, AUDIO_CC, AON_CC: clocks are PRM/ADSP owned        */
    QCOMAUD_BLK_DMA         = 3, /* LPAIF codec-DMA engines: driven by the ADSP CODEC_DMA modules      */
    QCOMAUD_BLK_ACCESS_CTRL = 4, /* XPU / VMIDMT protection units: never touch                        */
    QCOMAUD_BLK_PINCTRL     = 5, /* LPI TLMM: pin muxing, not touched by any SHENG driver today          */
    QCOMAUD_BLK_CONTAINER   = 6  /* whole-macro window (only used for containment checks)            */
};

typedef struct qcomaud_lpass_block {
    const char *name;   /* exact HWIO name from the ADSP image */
    uint32_t    pa;
    uint32_t    size;
    uint8_t     kind;   /* enum qcomaud_lpass_kind */
} qcomaud_lpass_block;

/* Capture-relevant subset of the [FW] HWIO table, physical addresses = 0x06000000 + HWIO offset. */
QCOMAUD_INLINE const qcomaud_lpass_block *qcomaud_lpass_blocks(size_t *count)
{
    static const qcomaud_lpass_block k[] = {
        { "LPASS_TX_TX_MACRO",                                    0x06AE0000u, 0x1000u,  QCOMAUD_BLK_CONTAINER },
        { "LPASS_TX_TX_CLK_RST_CTRL_TX_CLK_RST_CTRL_TX_CLK_RST_CTRL", 0x06AE0000u, 0x20u, QCOMAUD_BLK_CLOCK },
        { "LPASS_TX_TX_TOP_CSR",                                  0x06AE0080u, 0x80u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_TX_INP_MUX_TX_INP_MUX_TX_INP_MUX",            0x06AE0100u, 0x60u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX0",                                     0x06AE0400u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX1",                                     0x06AE0480u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX2",                                     0x06AE0500u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX3",                                     0x06AE0580u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX4",                                     0x06AE0600u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX5",                                     0x06AE0680u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX6",                                     0x06AE0700u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_TX_CDC_TX7",                                     0x06AE0780u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_VA_MACRO",                                       0x06D44000u, 0x2000u,  QCOMAUD_BLK_CONTAINER },
        { "LPASS_VA_CLK_RST_CTRL_VA_CLK_RST_CTRL_VA_CLK_RST_CTRL", 0x06D44000u, 0x20u,   QCOMAUD_BLK_CLOCK },
        { "LPASS_VA_TOP_CSR",                                     0x06D44080u, 0x80u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_VA_INP_MUX",                                     0x06D44100u, 0x60u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_CDC_TX0",                                        0x06D44400u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_CDC_TX1",                                        0x06D44480u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_CDC_TX2",                                        0x06D44500u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_CDC_TX3",                                        0x06D44580u, 0x40u,    QCOMAUD_BLK_CAPTURE_REG },
        { "LPASS_RXTX_LPASS_VMIDMT_RXTX",                         0x06B3D000u, 0x1000u,  QCOMAUD_BLK_ACCESS_CTRL },
        { "LPASS_RXTX_LPASS_XPU_RXTX",                            0x06B3E000u, 0x1140u,  QCOMAUD_BLK_ACCESS_CTRL },
        { "LPASS_RXTX_LPASS_LPAIF_RXTX",                          0x06B40000u, 0x2B000u, QCOMAUD_BLK_DMA },
        { "LPASS_VA_LPAIF_VA",                                    0x06D00000u, 0x2B000u, QCOMAUD_BLK_DMA },
        { "LPASS_VA_LPASS_VMIDMT_VA",                             0x06D46000u, 0x1000u,  QCOMAUD_BLK_ACCESS_CTRL },
        { "LPASS_VA_LPASS_XPU_VA",                                0x06D4A000u, 0x1140u,  QCOMAUD_BLK_ACCESS_CTRL },
        { "AUDIO_CC",                                             0x06BC0000u, 0x38000u, QCOMAUD_BLK_CLOCK },
        { "MCC_LPASS_AON_CC",                                     0x06E00000u, 0x38000u, QCOMAUD_BLK_CLOCK },
        { "LPASS_LPASS_TLMM_CSR",                                 0x06E80000u, 0x20000u, QCOMAUD_BLK_PINCTRL },
    };
    if (count) *count = sizeof(k) / sizeof(k[0]);
    return k;
}

/* 1 if [pa, pa+len) lies completely inside [base, base+size) without 32-bit wraparound. */
QCOMAUD_INLINE int qcomaud_range_inside(uint32_t pa, uint32_t len, uint32_t base, uint32_t size)
{
    if (len == 0u || size == 0u) return 0;
    if (pa < base) return 0;
    if ((uint64_t)pa + (uint64_t)len > (uint64_t)base + (uint64_t)size) return 0;
    return 1;
}

/*
 * Mode-1 read whitelist for a FUTURE capture probe: 1 only for 4-byte aligned dword reads that lie
 * completely inside one QCOMAUD_BLK_CAPTURE_REG block. Clock / DMA / XPU / VMIDMT / LPI-TLMM blocks are
 * always rejected. NOTE: whitelisting is necessary, not sufficient - the macro registers are only
 * readable while their LPASS clocks are voted (see AUDIO_CAPTURE_GROUND_TRUTH.md "Safety").
 */
QCOMAUD_INLINE int qcomaud_lpass_probe_read_allowed(uint32_t pa, uint32_t len)
{
    size_t n = 0, i;
    const qcomaud_lpass_block *b = qcomaud_lpass_blocks(&n);
    if (len == 0u || (pa & 3u) != 0u || (len & 3u) != 0u) return 0;
    for (i = 0; i < n; i++) {
        if (b[i].kind != QCOMAUD_BLK_CAPTURE_REG) continue;
        if (qcomaud_range_inside(pa, len, b[i].pa, b[i].size)) return 1;
    }
    return 0;
}

/* Physical address of decimator n (CDC_TXn) of the TX (is_va=0, n<8) or VA (is_va=1, n<4) macro; 0 = invalid */
QCOMAUD_INLINE uint32_t qcomaud_dec_block_pa(int is_va, uint32_t n)
{
    if (is_va) {
        if (n >= QCOMAUD_VA_MACRO_NUM_DEC) return 0u;
        return QCOMAUD_VA_MACRO_PA + QCOMAUD_MACRO_DEC_OFF + n * QCOMAUD_MACRO_DEC_STRIDE;
    }
    if (n >= QCOMAUD_TX_MACRO_NUM_DEC) return 0u;
    return QCOMAUD_TX_MACRO_PA + QCOMAUD_MACRO_DEC_OFF + n * QCOMAUD_MACRO_DEC_STRIDE;
}

/* ---------------------------------------------------------------------------------------------
 * 2. VA-macro DMIC clock  [LNX] lpass-va-macro.c; register offsets cross-checked against [FW] TOP_CSR
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_VA_MACRO_MCLK_HZ         9600000u /* VA_MACRO_MCLK_FREQ (Linux); SHENG rate itself UNVERIFIED */
#define QCOMAUD_VA_DMIC0_CTL_OFF         0x0084u  /* CDC_VA_TOP_CSR_DMIC0_CTL; DMIC1/2/3_CTL at +4/+8/+0xC */
#define QCOMAUD_VA_DMIC_CTL_COUNT        4u       /* one CTL per DMIC pair: DMIC0/1, 2/3, 4/5, 6/7 */
#define QCOMAUD_VA_NUM_DMIC              8u
#define QCOMAUD_DMIC_EN_MASK             0x1u     /* CDC_VA_DMIC_EN_MASK     BIT(0)       */
#define QCOMAUD_DMIC_CLK_SEL_MASK        0xEu     /* CDC_VA_DMIC_CLK_SEL_MASK GENMASK(3,1) */
#define QCOMAUD_DMIC_CLK_SEL_SHIFT       1u

/* VA_MACRO_CLK_DIV_* enumerators (index written into CLK_SEL) */
enum qcomaud_dmic_div_sel {
    QCOMAUD_DMIC_DIV_2 = 0, QCOMAUD_DMIC_DIV_3 = 1, QCOMAUD_DMIC_DIV_4 = 2,
    QCOMAUD_DMIC_DIV_6 = 3, QCOMAUD_DMIC_DIV_8 = 4, QCOMAUD_DMIC_DIV_16 = 5,
    QCOMAUD_DMIC_DIV_COUNT = 6
};

/* Divider factor for a CLK_SEL index, 0 if the index is invalid. */
QCOMAUD_INLINE uint32_t qcomaud_dmic_div_factor(uint32_t sel)
{
    static const uint32_t f[QCOMAUD_DMIC_DIV_COUNT] = { 2u, 3u, 4u, 6u, 8u, 16u };
    return sel < (uint32_t)QCOMAUD_DMIC_DIV_COUNT ? f[sel] : 0u;
}

/* va_macro_validate_dmic_sample_rate(): mclk must be an exact multiple of the DMIC clock and the factor
 * must be one of 2/3/4/6/8/16. Returns 0 and stores the CLK_SEL index, or -1 (out untouched). */
QCOMAUD_INLINE int qcomaud_dmic_clk_div_sel(uint32_t mclk_hz, uint32_t dmic_hz, uint32_t *out_sel)
{
    uint32_t div, sel;
    if (!out_sel || dmic_hz == 0u || mclk_hz == 0u || (mclk_hz % dmic_hz) != 0u) return -1;
    div = mclk_hz / dmic_hz;
    for (sel = 0; sel < (uint32_t)QCOMAUD_DMIC_DIV_COUNT; sel++) {
        if (qcomaud_dmic_div_factor(sel) == div) { *out_sel = sel; return 0; }
    }
    return -1;
}

/* Offset (from the VA macro base) of the DMICn_CTL register serving dmic 0..7, 0 if invalid. */
QCOMAUD_INLINE uint32_t qcomaud_va_dmic_ctl_off(uint32_t dmic)
{
    if (dmic >= QCOMAUD_VA_NUM_DMIC) return 0u;
    return QCOMAUD_VA_DMIC0_CTL_OFF + (dmic / 2u) * 4u;
}

/* Read-modify-write value for a DMICn_CTL register: CLK_SEL[3:1] = sel, EN[0] = enable; other bits kept.
 * Returns -1 for an invalid sel (out untouched). */
QCOMAUD_INLINE int qcomaud_va_dmic_ctl_value(uint32_t old, uint32_t sel, int enable, uint32_t *out)
{
    uint32_t v;
    if (!out || sel >= (uint32_t)QCOMAUD_DMIC_DIV_COUNT) return -1;
    v = old & ~(QCOMAUD_DMIC_CLK_SEL_MASK | QCOMAUD_DMIC_EN_MASK);
    v |= (sel << QCOMAUD_DMIC_CLK_SEL_SHIFT) & QCOMAUD_DMIC_CLK_SEL_MASK;
    v |= enable ? QCOMAUD_DMIC_EN_MASK : 0u;
    *out = v;
    return 0;
}

/* va_dmic_clk_enable(): the two DMICs of a pair share one clock; refcount per pair. */
typedef struct qcomaud_dmic_clk_state {
    uint8_t pair_cnt[QCOMAUD_VA_DMIC_CTL_COUNT];
} qcomaud_dmic_clk_state;

enum qcomaud_dmic_clk_action {
    QCOMAUD_DMIC_CLK_ERROR   = -1, /* bad dmic index, refcount underflow or saturation: state unchanged */
    QCOMAUD_DMIC_CLK_NONE    = 0,  /* pair clock already in the requested state                         */
    QCOMAUD_DMIC_CLK_PROGRAM = 1,  /* first user: program CLK_SEL then set EN                              */
    QCOMAUD_DMIC_CLK_DISABLE = 2   /* last user gone: clear EN                                             */
};

QCOMAUD_INLINE int qcomaud_dmic_clk_ref(qcomaud_dmic_clk_state *st, uint32_t dmic, int enable)
{
    uint8_t *c;
    if (!st || dmic >= QCOMAUD_VA_NUM_DMIC) return QCOMAUD_DMIC_CLK_ERROR;
    c = &st->pair_cnt[dmic / 2u];
    if (enable) {
        if (*c == UINT8_MAX) return QCOMAUD_DMIC_CLK_ERROR;
        (*c)++;
        return *c == 1u ? QCOMAUD_DMIC_CLK_PROGRAM : QCOMAUD_DMIC_CLK_NONE;
    }
    if (*c == 0u) return QCOMAUD_DMIC_CLK_ERROR;
    (*c)--;
    return *c == 0u ? QCOMAUD_DMIC_CLK_DISABLE : QCOMAUD_DMIC_CLK_NONE;
}

/* ---------------------------------------------------------------------------------------------
 * 3. AudioReach IDs for a capture graph
 *    [HW] = already used by the playback path in qcom_aud_hw.c (checked byte-for-byte by the test)
 *    [FW] = present in the ADSP static module table (segment b33)   [LNX] = public Linux audioreach.h
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_AR_MODULE_ID_WR_SHARED_MEM_EP   0x07001000u /* [HW][FW][LNX] APPS -> DSP (playback) */
#define QCOMAUD_AR_MODULE_ID_RD_SHARED_MEM_EP   0x07001001u /* [FW][LNX]     DSP -> APPS (capture)  */
#define QCOMAUD_AR_MODULE_ID_PCM_CNV            0x07001003u /* [HW][LNX]                            */
#define QCOMAUD_AR_MODULE_ID_PCM_ENC            0x07001004u /* [FW][LNX]                            */
#define QCOMAUD_AR_MODULE_ID_PCM_DEC            0x07001005u /* [HW][FW][LNX]                        */
#define QCOMAUD_AR_MODULE_ID_I2S_SINK           0x0700100Au /* [HW][FW][LNX]                        */
#define QCOMAUD_AR_MODULE_ID_I2S_SOURCE         0x0700100Bu /* [FW][LNX]                            */
#define QCOMAUD_AR_MODULE_ID_CODEC_DMA_SINK     0x07001023u /* [FW][LNX]                            */
#define QCOMAUD_AR_MODULE_ID_CODEC_DMA_SOURCE   0x07001024u /* [FW][LNX] LPAIF RXTX/VA TX -> graph  */
#define QCOMAUD_AR_PARAM_ID_CODEC_DMA_INTF_CFG  0x08001063u /* [LNX] only (param IDs are code immediates) */
#define QCOMAUD_AR_PARAM_ID_RSC_LPASS_CORE      0x0800102Bu /* [HW] */
#define QCOMAUD_AR_PARAM_ID_RSC_AUDIO_HW_CLK    0x0800102Cu /* [HW] */
#define QCOMAUD_AR_PRM_CMD_REQUEST_HW_RSC       0x0100100Fu /* [HW] */
#define QCOMAUD_AR_PRM_CMD_RELEASE_HW_RSC       0x01001010u /* [HW] */
#define QCOMAUD_AR_APM_CMD_GRAPH_OPEN           0x01001000u /* [HW] */
#define QCOMAUD_AR_APM_CMD_GRAPH_PREPARE        0x01001001u /* [HW] */
#define QCOMAUD_AR_APM_CMD_GRAPH_START          0x01001002u /* [HW] */
#define QCOMAUD_AR_APM_CMD_GRAPH_STOP           0x01001003u /* [HW] */
#define QCOMAUD_AR_APM_CMD_GRAPH_CLOSE          0x01001004u /* [HW] */

/* Codec-DMA active_channels_mask = (1 << num_channels) - 1 (Linux audioreach_codec_dma_set_media_format).
 * Valid for 1..8 channels; 0 = invalid request. */
#define QCOMAUD_CODEC_DMA_MAX_CH 8u
QCOMAUD_INLINE uint32_t qcomaud_codec_dma_ch_mask(uint32_t num_channels)
{
    if (num_channels == 0u || num_channels > QCOMAUD_CODEC_DMA_MAX_CH) return 0u;
    return (1u << num_channels) - 1u;
}

/* ---------------------------------------------------------------------------------------------
 * 4. PCM capture format arithmetic for the future PortCls capture pin (WAVEFORMATEX rules)
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_CAP_RATE_HZ   48000u /* default capture rate */
#define QCOMAUD_CAP_BITS      16u
#define QCOMAUD_CAP_MAX_CH    4u     /* repo doc: resourcemanager.xml capture backend "1-4 ch" (UNVERIFIED) */

/* nBlockAlign = channels * bits/8. Returns 0 for unsupported input (bits not 8/16/24/32, ch 0 or > 8). */
QCOMAUD_INLINE uint32_t qcomaud_pcm_block_align(uint32_t channels, uint32_t bits)
{
    if (channels == 0u || channels > QCOMAUD_CODEC_DMA_MAX_CH) return 0u;
    if (bits != 8u && bits != 16u && bits != 24u && bits != 32u) return 0u;
    return channels * (bits / 8u);
}

/* Bytes for `ms` milliseconds of PCM; requires rate*ms to be a whole number of frames (rate*ms % 1000 == 0).
 * Returns 0 on success, -1 on invalid input or 32-bit overflow (out untouched). */
QCOMAUD_INLINE int qcomaud_pcm_bytes_for_ms(uint32_t rate, uint32_t channels, uint32_t bits, uint32_t ms,
                                          uint32_t *out)
{
    uint64_t frames_x1000, bytes;
    uint32_t ba = qcomaud_pcm_block_align(channels, bits);
    if (!out || ba == 0u || rate == 0u || ms == 0u) return -1;
    frames_x1000 = (uint64_t)rate * (uint64_t)ms;
    if (frames_x1000 % 1000u) return -1;
    bytes = (frames_x1000 / 1000u) * (uint64_t)ba;
    if (bytes > 0xFFFFFFFFu) return -1;
    *out = (uint32_t)bytes;
    return 0;
}

/* WaveRT uses left-aligned valid bits. AudioReach uses signed Q15 or
 * right-aligned Q23. WaveRT can also carry packed 24-bit PCM. */
QCOMAUD_INLINE uint32_t qaud_host_frame(uint32_t width) {
    return width == 24U ? 6U : width == 32U ? 8U : 4U;
}
QCOMAUD_INLINE uint32_t qaud_valid_from_width(uint32_t width) {
    return width == 16U ? 16U : (width == 24U || width == 32U) ? 24U : 0U;
}
/* Unpack to Windows left-aligned S24-in-32 before the existing in-place EQ. */
QCOMAUD_INLINE void qaud_unpack24(uint32_t *dst, const uint8_t *src, uint32_t samples) {
    for (uint32_t i = 0; i < samples; ++i, src += 3)
        dst[i] = ((uint32_t)src[0] << 8) | ((uint32_t)src[1] << 16) | ((uint32_t)src[2] << 24);
}
QCOMAUD_INLINE uint32_t qaud_container(uint32_t bits) { return bits == 24U ? 32U : 16U; }
QCOMAUD_INLINE uint32_t qaud_frame(uint32_t bits) { return qaud_container(bits) / 4U; }
QCOMAUD_INLINE uint32_t qcomaud_10ms_bytes(uint32_t bits) { return 480U * qaud_frame(bits); }
QCOMAUD_INLINE int qaud_valid_bits(uint32_t bits) { return bits == 16U || bits == 24U; }

/* CS35L43 reference clock and FS monitor settings at a fixed 48 kHz. */
typedef struct { uint32_t bclk, pll, monitor; } QAUD_CLOCK;
QCOMAUD_INLINE QAUD_CLOCK qaud_clock(uint32_t bits) {
    const QAUD_CLOCK s16 = {1536000U, 0x1bU, 71U | (115U << 12)};
    const QAUD_CLOCK s24 = {3072000U, 0x21U, 36U | (60U << 12)};
    return bits == 24U ? s24 : s16;
}

/* Leave at least one chunk outside the initial refill burst so a single
 * poll cannot consume an entire WaveRT ring. Stage slots are 64 B aligned. */
QCOMAUD_INLINE uint32_t qaud_queue_depth(uint32_t ring, uint32_t stage, uint32_t chunk, uint32_t target) {
    if (!chunk || ring / chunk < 2U) return 0U;
    uint32_t limit = ring / chunk - 1U;
    uint32_t slots = stage / chunk;
    if (limit > slots) limit = slots;
    return limit < target ? limit : target;
}

QCOMAUD_INLINE int qcomaud_capture_fmt_check(uint32_t rate, uint32_t channels, uint32_t bits)
{
    if (rate != QCOMAUD_CAP_RATE_HZ || !qaud_valid_bits(bits)) return -1;
    if (channels == 0u || channels > QCOMAUD_CAP_MAX_CH) return -1;
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * 7. CS35L43 Digital Volume Mapping (Linux mainline sound/soc/codecs/cs35l41.c 1:1 parity)
 *    Register AMP_DIG_VOL_CTRL (0x6000):
 *      - bit 15     : AMP_HPF_EN (1)
 *      - bits [13:3]: 11-bit signed two's complement PCM volume (0.125 dB/step)
 *                     0x4CF (-817) = Hardware MUTE
 *                     0x4D0 (-816) = -102.000 dB
 *                     0x7FF (-1)   = -0.125 dB
 *                     0x000 (0)    = 0.000 dB (digital max matching mainline sheng HiFi.conf)
 *      - bits [2:0] : PCM Soft Ramp = 0x04 (4 ms)
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_CS35L43_AMP_CTRL_BASE  ((1u << 15) | 0x04u)
#define QCOMAUD_CS35L43_AMP_CTRL_MUTE  (QCOMAUD_CS35L43_AMP_CTRL_BASE | (0x4CFu << 3))
#define QCOMAUD_CS35L43_VOL_MIN_DB_Q16 (-102 * 65536)
#define QCOMAUD_CS35L43_VOL_MAX_DB_Q16 (0)
#define QCOMAUD_CS35L43_VOL_STEP_Q16   (8192) /* 0.125 dB */

QCOMAUD_INLINE uint32_t qcomaud_cs35l43_amp_ctrl(int32_t fixed_db_q16, int muted)
{
    int32_t steps;
    uint32_t vol11;
    if (muted != 0 || fixed_db_q16 <= QCOMAUD_CS35L43_VOL_MIN_DB_Q16) {
        return QCOMAUD_CS35L43_AMP_CTRL_MUTE;
    }
    if (fixed_db_q16 > QCOMAUD_CS35L43_VOL_MAX_DB_Q16) {
        fixed_db_q16 = QCOMAUD_CS35L43_VOL_MAX_DB_Q16;
    }
    /* Round negative fixed-point dB to nearest 0.125 dB step (8192 Q16 units). */
    steps = (fixed_db_q16 - (QCOMAUD_CS35L43_VOL_STEP_Q16 / 2)) / QCOMAUD_CS35L43_VOL_STEP_Q16;
    if (steps > 0) steps = 0;
    if (steps < -816) steps = -816;
    vol11 = ((uint32_t)steps) & 0x7FFu;
    return QCOMAUD_CS35L43_AMP_CTRL_BASE | (vol11 << 3);
}

/* ---------------------------------------------------------------------------------------------
 * 8. DisplayPort Audio (SM8550 DP0) AudioReach IDs, Alt-Mode HPD Predicate & Q15 PCM Scaling
 *    [LNX] sound/soc/qcom/qdsp6/audioreach.{c,h} + q6apm-lpass-dais.c
 * ------------------------------------------------------------------------------------------- */
#define QCOMAUD_AR_MODULE_ID_DISPLAY_PORT_SINK    0x07001069u
#define QCOMAUD_AR_PARAM_ID_DISPLAY_PORT_INTF_CFG 0x08001154u
#define QCOMAUD_DP_VOL_MIN_DB_Q16                 (-102 * 65536)
#define QCOMAUD_DP_VOL_MAX_DB_Q16                 (0)
#define QCOMAUD_DP_GAIN_UNITY_Q15                 32768u

/* Decode WINSHENG_DP_ALTMODE_PACK: connected when magic==0x5A, hpd==1, and mux>=2 (DP4LN/USB3+DP). */
QCOMAUD_INLINE int qcomaud_dp_altmode_is_connected(uint32_t packed)
{
    uint32_t magic = (packed >> 24) & 0xFFu;
    uint32_t hpd   = (packed >> 16) & 1u;
    uint32_t mux   = (packed >> 6)  & 0xFu;
    return (magic == 0x5Au && hpd != 0u && mux >= 2u) ? 1 : 0;
}

/* Convert Windows Q16 dB (-102.0..0.0 dB) + mute flag to Q15 linear gain [0..32768] (zero FP). */
QCOMAUD_INLINE uint16_t qcomaud_dp_vol_q16_to_q15(int32_t fixed_db_q16, int muted)
{
    /* Exact round(32768 * 10^(-dB / 20)) for integer attenuation 0..102 dB */
    static const uint16_t kDbAttenQ15[103] = {
        32768u, 29205u, 26029u, 23198u, 20675u, 18427u, 16423u, 14637u,
        13045u, 11627u, 10362u,  9235u,  8231u,  7336u,  6538u,  5827u,
         5193u,  4629u,  4125u,  3677u,  3277u,  2920u,  2603u,  2320u,
         2068u,  1843u,  1642u,  1464u,  1305u,  1163u,  1036u,   924u,
          823u,   734u,   654u,   583u,   519u,   463u,   413u,   368u,
          328u,   292u,   260u,   232u,   207u,   184u,   164u,   146u,
          130u,   116u,   104u,    92u,    82u,    73u,    65u,    58u,
           52u,    46u,    41u,    37u,    33u,    29u,    26u,    23u,
           21u,    18u,    16u,    15u,    13u,    12u,    10u,     9u,
            8u,     7u,     7u,     6u,     5u,     5u,     4u,     4u,
            3u,     3u,     3u,     2u,     2u,     2u,     2u,     1u,
            1u,     1u,     1u,     1u,     1u,     1u,     1u,     1u,
            0u,     0u,     0u,     0u,     0u,     0u,     0u
    };
    uint32_t atten_q16, whole, frac, hi, lo, interp;
    if (muted != 0 || fixed_db_q16 <= QCOMAUD_DP_VOL_MIN_DB_Q16) {
        return 0u;
    }
    if (fixed_db_q16 >= QCOMAUD_DP_VOL_MAX_DB_Q16) {
        return (uint16_t)QCOMAUD_DP_GAIN_UNITY_Q15;
    }
    atten_q16 = (uint32_t)(-fixed_db_q16);
    whole     = atten_q16 >> 16;
    frac      = atten_q16 & 0xFFFFu;
    if (whole >= 102u) {
        return 0u;
    }
    hi = (uint32_t)kDbAttenQ15[whole];
    lo = (uint32_t)kDbAttenQ15[whole + 1u];
    interp = hi - (((hi - lo) * frac + 32768u) >> 16);
    return (uint16_t)interp;
}

/* Scale interleaved 16-bit stereo PCM frames by Q15 per-channel gains [0..32768]. */
QCOMAUD_INLINE void qcomaud_dp_scale_stereo_pcm16(
    uint8_t       *dst,
    const uint8_t *src,
    uint32_t       bytes,
    uint16_t       gain_l_q15,
    uint16_t       gain_r_q15
) {
    uint32_t frames, i;
    if (!dst || !src || bytes == 0u) return;
    if (gain_l_q15 == 0u && gain_r_q15 == 0u) {
        for (i = 0u; i < bytes; i++) dst[i] = 0u;
        return;
    }
    if (gain_l_q15 >= (uint16_t)QCOMAUD_DP_GAIN_UNITY_Q15 &&
        gain_r_q15 >= (uint16_t)QCOMAUD_DP_GAIN_UNITY_Q15) {
        for (i = 0u; i < bytes; i++) dst[i] = src[i];
        return;
    }
    frames = bytes / 4u;
    for (i = 0u; i < frames; i++) {
        uint32_t off = i * 4u;
        int16_t sl = (int16_t)((uint16_t)src[off + 0u] | ((uint16_t)src[off + 1u] << 8));
        int16_t sr = (int16_t)((uint16_t)src[off + 2u] | ((uint16_t)src[off + 3u] << 8));
        int32_t ol = ((int32_t)sl * (int32_t)gain_l_q15) >> 15;
        int32_t or_ = ((int32_t)sr * (int32_t)gain_r_q15) >> 15;
        if (ol > 32767) ol = 32767; else if (ol < -32768) ol = -32768;
        if (or_ > 32767) or_ = 32767; else if (or_ < -32768) or_ = -32768;
        dst[off + 0u] = (uint8_t)((uint16_t)ol & 0xFFu);
        dst[off + 1u] = (uint8_t)(((uint16_t)ol >> 8) & 0xFFu);
        dst[off + 2u] = (uint8_t)((uint16_t)or_ & 0xFFu);
        dst[off + 3u] = (uint8_t)(((uint16_t)or_ >> 8) & 0xFFu);
    }
    for (i = frames * 4u; i < bytes; i++) {
        dst[i] = 0u;
    }
}

/* DisplayPort Audio silent keepalive hold policy.
 * Prevents DP/HDMI monitors (e.g. LG HDR 4K) from putting their audio DAC into deep sleep
 * between pauses/chimes (4-5s re-lock blackout), while tearing down immediately on DP unplug,
 * display-off (Modern Standby), shutdown, or optional idle timeout.
 *   hold_sec == 0          : disabled (immediate ADSP graph teardown on stream stop)
 *   hold_sec == 0xFFFFFFFF : hold while DP jack connected && display on
 *   hold_sec > 0           : hold up to hold_sec seconds while DP jack connected && display on */
#define QCOMAUD_DP_IDLE_HOLD_INFINITE 0xFFFFFFFFu

QCOMAUD_INLINE int qcomaud_dp_keepalive_should_hold(
    int      jack_connected,
    int      display_off,
    int      force_teardown,
    uint32_t hold_sec,
    uint64_t idle_elapsed_ms
) {
    if (!jack_connected || display_off || force_teardown || hold_sec == 0u) {
        return 0;
    }
    if (hold_sec == QCOMAUD_DP_IDLE_HOLD_INFINITE) {
        return 1;
    }
    return (idle_elapsed_ms < ((uint64_t)hold_sec * 1000ULL)) ? 1 : 0;
}

#endif /* QCOMAUD_LPASS_PROTO_H */
