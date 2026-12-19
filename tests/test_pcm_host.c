#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "qcom_lpass_proto.h"
#include "qcom_spk_eq.h"

int main(void) {
    assert(!qaud_valid_bits(32) && !qaud_valid_bits(8));
    for (unsigned bits = 16; bits <= 24; bits += 8) {
        unsigned ms = qaud_frame(bits) * 48;
        assert(qcomaud_capture_fmt_check(48000, 2, bits) == 0);
        assert(qcomaud_capture_fmt_check(16000, 2, bits) != 0);
        assert(qcomaud_capture_fmt_check(32000, 2, bits) != 0);
        assert(qcomaud_capture_fmt_check(44100, 2, bits) != 0);
        assert(qcomaud_capture_fmt_check(96000, 2, bits) != 0);
        assert(qaud_clock(bits).bclk == 48000 * qaud_container(bits) * 2);
        assert(qaud_queue_depth(20*ms, 8192, 2*ms, 6) == 6);
        assert(qaud_queue_depth(10*ms, 8192, 2*ms, 6) == 4);
        assert(qaud_queue_depth(20*ms, 8192, 5*ms, 3) == 3);
        assert(qaud_queue_depth(20*ms, 4*ms, 2*ms, 6) == 2);
    }
    assert(qaud_host_frame(24) == 6 && qaud_host_frame(32) == 8);
    assert(qaud_valid_from_width(24) == 24 && qaud_valid_from_width(32) == 24);
    assert(qaud_valid_from_width(20) == 0);
    uint8_t packed[] = {0, 1, 0, 0xff, 0xff, 0xff, 0, 0, 0x80, 0xff, 0xff, 0x7f};
    int32_t expanded[4];
    qaud_unpack24((uint32_t *)expanded, packed, 4);
    qaud_process_stereo(NULL, NULL, expanded, expanded, 2, 0, 24);
    assert(expanded[0] == 256 && expanded[1] == -1);
    assert(expanded[2] == -8388608 && expanded[3] == 8388607);
    int32_t input[] = {256, -256, 0x12345600, -0x12345600, INT32_MIN, 0x7fffff00};
    int32_t output[6] = {0};
    QCOMAUD_SPK_EQ_BLOB cfg = {0};
    QCOMAUD_SPK_EQ_STATE st = {0};
    qaud_process_stereo(&st, &cfg, output, input, 3, 0, 24);
    for (int i=0; i<6; i++) assert(output[i] == input[i] / 256);
    cfg.mode = QCOMAUD_SPK_EQ_MODE_ACTIVE;
    cfg.pre_gain_q15 = 32768;
    cfg.num_stages = 1;
    cfg.stages[0].b0 = QCOMAUD_SPK_EQ_QONE;
    memset(output, 0, sizeof(output));
    qaud_process_stereo(&st, &cfg, output, input, 3, 0, 24);
    for (int i=0; i<6; i++) assert(output[i] == input[i] / 256);
    cfg.pre_gain_q15 = 65536;
    qaud_process_stereo(&st, &cfg, output, input, 3, 0, 24);
    assert(output[4] == -8388608 && output[5] == 8388607);
    cfg.flags = QCOMAUD_SPK_EQ_FLAG_SOFTCLIP;
    qaud_process_stereo(&st, &cfg, output, input, 3, 0, 24);
    assert(output[4] < -7300000 && output[4] > -8388608);
    assert(output[5] > 7300000 && output[5] < 8388607);
    return 0;
}
