/*
 * test_battmgr_ucsi_host.c - Host ASan/UBSan unit tests for QcomAudio
 * non-blocking PMIC GLink reactor:
 *   - Strict UCSI 6.5.4 ACK_CC_CI, buf_len 48/528, SET_UOR Host/DFP
 *   - Concurrent UCSI notification handling during Dual-FG & MiPPS waits
 *   - Exact MiPPS ordering: Dual-FG -> PDO2 -> SET_UOR -> 200ms -> SVID -> VDM 1..5 -> Reverse -> PdVerified
 *   - PDO2==0 guard (no SET_UOR), non-Xiaomi SVID guard (no VDM), Reverse non-fatal timeout
 *   - Disconnect / replug cancellation & re-authentication
 *   - Host SDP/CDP ICL policy (never overrides PD/PPS even when UsbType==1 & RealType==6)
 *   - Stale snapshot retention on single-property timeout/error & keyboard plugin coalescing
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qcom_battmgr_mipps.h"

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}
static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}
static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static const uint8_t kTestFgKey0[32] = {
    0x45,0xf0,0xf5,0xa0,0x23,0xb0,0x9a,0x74,0x37,0xd9,0xb8,0x5a,0x6e,0xa2,0x03,0x35,
    0x39,0x32,0x1d,0x54,0x37,0xb9,0x54,0x3f,0x3f,0x22,0x92,0xe0,0xc9,0x66,0xd6,0x75
};
static const uint8_t kTestMippsKey2[32] = {
    0x83,0xd3,0x06,0x25,0xcb,0x0f,0x7c,0xe6,0xd4,0x96,0x49,0xff,0x4c,0xfc,0xf9,0xce,
    0xbe,0x62,0x46,0x9b,0x57,0xe3,0x1b,0xa6,0x2d,0x01,0xde,0x28,0x10,0xff,0x62,0x1a
};

#define MOCK_RX_CAP 32

typedef struct MockEnv {
    uint64_t now_ms;
    /* UCSI PPM state */
    uint16_t version;
    uint32_t buf_len;
    uint32_t cci;
    uint8_t  msg_in[32];
    uint32_t conn_status;
    uint16_t local_pd, status_pd;
    uint32_t rdo;
    uint32_t rdo_on_ack;
    int zero_features, reject_pdos, bad_pdo_length, get_pdos_count;
    uint8_t pdo_count, cap_len, status_len;
    uint32_t pdos[7];
    uint32_t sink_pdos[7], usb_max_ua;
    int sink_count, sink_reads, reject_sink, bad_sink_page, drop_sink, fail_sink_send, reject_source_page2, drop_source;
    uint64_t pdo_sent_ms[2][8];
    int pdo_errors[2], busy_pdo_once, fail_page2_ack, drop_page2_ack_resp, drop_source_write_resp;
    int display_off;
    int      awaiting_ack;
    int      pending_conn_change;
    int      raise_conn_change_on_ntfy2;
    int      ntfy_enable_seen;
    int      ack_cc_count;
    int      ack_ci_count;
    int      pan_en_count;
    int      pan_ack_count;
    int      reset_count;
    int      set_uor_count;
    uint64_t set_uor_time_ms;
    int      cmd_count;
    uint64_t cmds[128];
    int      strict_ack_violation;
    int      buf_len_violation;

    /* RX packet ring */
    uint8_t  rx_q[MOCK_RX_CAP][640];
    uint32_t rx_len[MOCK_RX_CAP];
    int      rx_head;
    int      rx_tail;

    /* BATTMGR / MiPPS simulated firmware state */
    uint32_t usb_online;
    uint32_t usb_type;
    uint32_t usb_adap_type;
    uint32_t usb_ulim_ua;
    uint32_t real_type;
    uint32_t fg_auth[2];
    uint8_t  fg_challenge[2][32];
    uint32_t pdo2;
    uint32_t pdo2_read_count;
    int reject_uor, drop_uor, reject_auto, drop_auto, fail_get_error;
    int error_reads, auto_power_count;
    uint32_t svid;
    uint32_t svid_read_count;
    uint64_t first_svid_read_ms;
    int      svid_requires_host_role;
    uint32_t adapter_id;
    uint32_t uvdm_state;
    uint32_t vdm_write_count;
    uint32_t pd_verified;
    uint32_t fastchg_mode;
    uint32_t power_max;
    uint32_t input_suspend;
    uint32_t kbd_plugin_val;
    int      kbd_plugin_writes;
    int      icl_write_count;
    uint32_t last_icl_written_ua;
    int      icl_reflect_write;
    int      icl_fail_once;
    int      icl_switch_to_pd;
    const BM_CLIENT *icl_wait_for_pd;
    int      fail_reverse_auth;
    int      drop_volt_prop;
    int      error_curr_prop;
    uint8_t  vdm_challenge_be[16];
    uint8_t  vdm_reverse_be[16];
    int      reverse_auth_matched;
    /* Event injection hooks */
    int      inject_ind_on_vdm4;
    int      inject_disconnect_on_vdm4;
    /* v2.2.8 / UniXNU-sheng#174 + FG1 + UCSI delay/latch test hooks */
    int      notif_req_count;
    int      notif_req_bad;
    int      input_suspend_write_count;
    int      fg_auth_zero_writes;
    int      fg1_corrupt_left;
    uint64_t fg1_first_digest_ms;
    uint64_t ucsi_first_read_ms;
    int      keep_conn_change_until_ack;
    int      batt_curr_override_en;
    int32_t  batt_curr_override_ua;
    uint32_t usb_volt_override_uv;
    uint32_t usb_volt_max_uv, usb_real_type, usb_temp_raw, usb_compliant, usb_moisture;
    uint32_t usb_curr_override_ua;
    uint32_t batt_health;
    uint32_t batt_soh;
    uint32_t fg1_rm_override;
    uint32_t fg2_rm_override;
    uint32_t smart_chg_val;
    int      smart_chg_nav_unsupported;
    int      smart_chg_writes;
    uint32_t smart_chg_write_log[16];
} MockEnv;

static void mock_push_rx(MockEnv *m, const uint8_t *pkt, uint32_t len) {
    assert(len <= 640U);
    int next = (m->rx_tail + 1) % MOCK_RX_CAP;
    assert(next != m->rx_head);
    memcpy(m->rx_q[m->rx_tail], pkt, len);
    m->rx_len[m->rx_tail] = len;
    m->rx_tail = next;
}

static void mock_push_ucsi_ind(MockEnv *m) {
    uint8_t ind[20];
    memset(ind, 0, sizeof(ind));
    wr_le32(ind + 0, PMIC_GLINK_OWNER_USBC);
    wr_le32(ind + 4, PMIC_GLINK_NOTIFY);
    wr_le32(ind + 8, UC_UCSI_USBC_NOTIFY_IND);
    wr_le32(ind + 12, 1U);
    wr_le32(ind + 16, 0U);
    mock_push_rx(m, ind, sizeof(ind));
}

static void mock_push_pan_ind(MockEnv *m, uint32_t port) {
    uint8_t ind[16];
    memset(ind, 0, sizeof(ind));
    wr_le32(ind + 0, PMIC_GLINK_OWNER_USBC_PAN);
    wr_le32(ind + 4, PMIC_GLINK_NOTIFY);
    wr_le32(ind + 8, USBC_NOTIFY_IND);
    ind[12] = (uint8_t)port;
    mock_push_rx(m, ind, sizeof(ind));
}

static uint32_t make_conn_status(uint8_t opmode, uint8_t conn, uint8_t pdir,
                                 uint8_t pflags, uint8_t ptype, uint16_t chg) {
    return (uint32_t)chg |
           ((uint32_t)(opmode & 7U) << 16) |
           ((uint32_t)(conn & 1U) << 19) |
           ((uint32_t)(pdir & 1U) << 20) |
           ((uint32_t)pflags << 21) |
           ((uint32_t)(ptype & 7U) << 29);
}

static int mock_send(void *ctx, const uint8_t *buf, uint32_t len) {
    MockEnv *m = (MockEnv *)ctx;
    assert(len >= 12U);
    uint32_t owner  = rd_le32(buf + 0);
    uint32_t opcode = rd_le32(buf + 8);

    if (owner == PMIC_GLINK_OWNER_BATTMGR) {
        if (opcode == BATTMGR_REQUEST_NOTIFICATION) {
            m->notif_req_count++;
            uint32_t msg_type = rd_le32(buf + 4);
            if (len != 28U || msg_type != PMIC_GLINK_REQ_RESP ||
                rd_le32(buf + 12) != 0U || rd_le32(buf + 16) != 0U ||
                rd_le32(buf + 20) != 1U || rd_le32(buf + 24) != 100U) {
                m->notif_req_bad = 1;
            }
            uint8_t rsp[16];
            memset(rsp, 0, sizeof(rsp));
            wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
            wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
            wr_le32(rsp + 8, BATTMGR_REQUEST_NOTIFICATION);
            mock_push_rx(m, rsp, sizeof(rsp));
            return 0;
        }
        /* XM digest (52B) */
        if ((opcode == BATTMGR_XM_PROPERTY_SET || opcode == BATTMGR_XM_PROPERTY_GET) &&
            len == 52U && rd_le32(buf + 12) == XM_BATT_VERIFY_DIGEST) {
            uint8_t slave = buf[48] ? 1U : 0U;
            if (opcode == BATTMGR_XM_PROPERTY_SET) {
                if (slave == 0U && m->fg1_first_digest_ms == 0ULL) {
                    m->fg1_first_digest_ms = m->now_ms;
                }
                memcpy(m->fg_challenge[slave], buf + 16, 32U);
                uint8_t rsp[24];
                memset(rsp, 0, sizeof(rsp));
                wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
                wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
                wr_le32(rsp + 8, opcode);
                wr_le32(rsp + 12, XM_BATT_VERIFY_DIGEST);
                mock_push_rx(m, rsp, sizeof(rsp));
            } else {
                uint8_t rsp[16 + 32];
                memset(rsp, 0, sizeof(rsp));
                wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
                wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
                wr_le32(rsp + 8, opcode);
                wr_le32(rsp + 12, XM_BATT_VERIFY_DIGEST);
                bm_hmac_sha256(kTestFgKey0, 32U, m->fg_challenge[slave], 32U, rsp + 16);
                if (slave == 0U && m->fg1_corrupt_left > 0) {
                    m->fg1_corrupt_left--;
                    rsp[16] ^= 0xFFU;
                }
                mock_push_rx(m, rsp, sizeof(rsp));
            }
            return 0;
        }
        /* XM VDM 32B block */
        if ((opcode == BATTMGR_XM_PROPERTY_SET || opcode == BATTMGR_XM_PROPERTY_GET) && len == 32U) {
            uint32_t prop = rd_le32(buf + 12);
            if (opcode == BATTMGR_XM_PROPERTY_SET) {
                m->vdm_write_count++;
                if (prop == XM_BATT_VDM_CMD_SESSION_SEED) {
                    m->uvdm_state = 4U;
                    if (m->inject_ind_on_vdm4) {
                        m->inject_ind_on_vdm4 = 0;
                        m->pending_conn_change = 1;
                        mock_push_ucsi_ind(m);
                    }
                    if (m->inject_disconnect_on_vdm4) {
                        m->inject_disconnect_on_vdm4 = 0;
                        m->usb_online = 0U;
                        m->conn_status = make_conn_status(0, 0, 0, 0, 0, UCSI_CONSTAT_CHANGE_CONNECT);
                        m->pending_conn_change = 1;
                        mock_push_ucsi_ind(m);
                    }
                } else if (prop == XM_BATT_VDM_CMD_AUTHENTICATION) {
                    bm_vdm_unpack_wire_to_be16(buf + 16, m->vdm_challenge_be);
                    m->uvdm_state = 5U;
                } else if (prop == XM_BATT_VDM_CMD_REVERSE_AUTHEN) {
                    bm_vdm_unpack_wire_to_be16(buf + 16, m->vdm_reverse_be);
                    uint8_t in[20], dig[32];
                    memcpy(in, m->vdm_challenge_be, 16U);
                    wr_be32(in + 16, m->adapter_id);
                    bm_hmac_sha256(kTestMippsKey2, 32U, in, 20U, dig);
                    if (memcmp(m->vdm_reverse_be, dig + 16, 16U) == 0) {
                        m->reverse_auth_matched = 1;
                    }
                    if (!m->fail_reverse_auth) {
                        m->uvdm_state = 8U;
                    }
                }
                uint8_t rsp[24];
                memset(rsp, 0, sizeof(rsp));
                wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
                wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
                wr_le32(rsp + 8, opcode);
                wr_le32(rsp + 12, prop);
                mock_push_rx(m, rsp, sizeof(rsp));
            } else {
                uint8_t rsp[32];
                memset(rsp, 0, sizeof(rsp));
                wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
                wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
                wr_le32(rsp + 8, opcode);
                wr_le32(rsp + 12, prop);
                if (prop == XM_BATT_VDM_CMD_AUTHENTICATION) {
                    uint8_t in[20], dig[32];
                    memcpy(in, m->vdm_challenge_be, 16U);
                    wr_be32(in + 16, m->adapter_id);
                    bm_hmac_sha256(kTestMippsKey2, 32U, in, 20U, dig);
                    bm_vdm_pack_be16_to_wire(dig, rsp + 16);
                }
                mock_push_rx(m, rsp, sizeof(rsp));
            }
            return 0;
        }
        /* Scalar property GET/SET (24B) */
        assert(len == 24U);
        uint32_t prop = rd_le32(buf + 16);
        uint32_t inval = rd_le32(buf + 20);
        uint32_t val = 0U;
        uint32_t res = 0U;

        if (opcode == BATTMGR_BAT_PROPERTY_GET) {
            if (prop == XM_WIRE_BATT_VOLT_NOW && m->drop_volt_prop) {
                return 0; /* simulate timeout by dropping response */
            }
            if (prop == XM_WIRE_BATT_CURR_NOW && m->error_curr_prop) {
                res = 5U; /* simulate firmware error */
            }
            if (prop == XM_WIRE_BATT_STATUS) val = WINSHENG_PSY_STATUS_CHARGING;
            else if (prop == XM_WIRE_BATT_HEALTH) val = m->batt_health ? m->batt_health : 1U;
            else if (prop == XM_WIRE_BATT_PRESENT) val = 1U;
            else if (prop == XM_WIRE_BATT_SOH) val = m->batt_soh ? m->batt_soh : 96U;
            else if (prop == XM_WIRE_BATT_CAPACITY) val = 6500U;
            else if (prop == XM_WIRE_BATT_VOLT_NOW) val = 4120000U;
            else if (prop == XM_WIRE_BATT_CURR_NOW) {
                val = m->batt_curr_override_en ? (uint32_t)m->batt_curr_override_ua : (uint32_t)(-1500000);
            }
            else if (prop == XM_WIRE_BATT_TEMP) val = 2850U;
            else if (prop == XM_WIRE_BATT_CHG_FULL_DESIGN) val = 9800000U;
            else if (prop == XM_WIRE_BATT_CHG_FULL) val = 9301000U;
        } else if (opcode == BATTMGR_USB_PROPERTY_GET) {
            if (prop == BM_USB_ONLINE) val = m->usb_online;
            else if (prop == BM_USB_TYPE) val = m->usb_type;
            else if (prop == BM_USB_ADAP_TYPE) val = m->usb_adap_type;
            else if (prop == BM_USB_REAL_TYPE) val = m->usb_real_type;
            else if (prop == BM_USB_VOLT_MAX) val = m->usb_volt_max_uv;
            else if (prop == BM_USB_TEMP) val = m->usb_temp_raw;
            else if (prop == BM_USB_TYPEC_COMPLIANT) val = m->usb_compliant;
            else if (prop == BM_USB_MOISTURE_DET_STS) val = m->usb_moisture;
            else if (prop == BM_USB_VOLT_NOW) {
                val = m->usb_volt_override_uv ? m->usb_volt_override_uv : (m->usb_online ? 5000000U : 0U);
            }
            else if (prop == BM_USB_CURR_NOW) val = m->usb_curr_override_ua;
            else if (prop == BM_USB_CURR_MAX) val = m->usb_max_ua;
            else if (prop == BM_USB_INPUT_CURR_LIMIT) val = m->usb_ulim_ua;
        } else if (opcode == BATTMGR_USB_PROPERTY_SET) {
            if (prop == BM_USB_INPUT_CURR_LIMIT) {
                if (m->icl_fail_once) {
                    m->icl_fail_once = 0;
                    if (m->icl_switch_to_pd) {
                        m->conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, 0);
                        m->real_type = m->usb_adap_type = WINSHENG_USB_TYPE_PD;
                        m->rdo = 0x2302F0BCU;
                        m->pending_conn_change = 1;
                        mock_push_ucsi_ind(m);
                    }
                    return -1;
                }
                if (m->icl_wait_for_pd && m->icl_wait_for_pd->ucsi_power_op_mode != UCSI_PWR_OPMODE_PD)
                    return -1;
                m->icl_write_count++;
                m->last_icl_written_ua = inval;
                if (m->icl_reflect_write) m->usb_ulim_ua = inval;
            }
        } else if (opcode == BATTMGR_XM_PROPERTY_GET) {
            if (prop == XM_BATT_FG1_RM) val = m->fg1_rm_override ? m->fg1_rm_override : 3000000U;
            else if (prop == XM_BATT_FG1_FCC) val = 4627000U;
            else if (prop == XM_BATT_FG2_RM) val = m->fg2_rm_override ? m->fg2_rm_override : 3050000U;
            else if (prop == XM_BATT_FG2_FCC) val = 4674000U;
            else if (prop == XM_BATT_REAL_TYPE) val = m->real_type;
            else if (prop == XM_BATT_AUTHENTIC) val = m->fg_auth[0];
            else if (prop == XM_BATT_SLAVE_AUTHENTIC) val = m->fg_auth[1];
            else if (prop == XM_BATT_PDO2) { m->pdo2_read_count++; val = m->pdo2; }
            else if (prop == XM_BATT_ADAPTER_SVID) {
                m->svid_read_count++;
                if (m->set_uor_count > 0 && m->first_svid_read_ms == 0ULL) {
                    m->first_svid_read_ms = m->now_ms;
                }
                val = (m->svid_requires_host_role && m->set_uor_count == 0) ? 0U : m->svid;
            }
            else if (prop == XM_BATT_ADAPTER_ID) val = m->adapter_id;
            else if (prop == XM_BATT_UVDM_STATE) val = m->uvdm_state;
            else if (prop == XM_BATT_PD_VERIFED) val = m->pd_verified;
            else if (prop == XM_BATT_FASTCHGMODE) val = m->fastchg_mode;
            else if (prop == XM_BATT_POWER_MAX) val = m->power_max;
            else if (prop == XM_BATT_INPUT_SUSPEND) val = m->input_suspend;
            else if (prop == XM_PROP_SMART_CHG) val = m->smart_chg_val;
        } else if (opcode == BATTMGR_XM_PROPERTY_SET) {
            if (prop == XM_BATT_INPUT_SUSPEND) {
                m->input_suspend_write_count++;
                assert(0 && "XM_BATT_INPUT_SUSPEND (0x2a) MUST NEVER BE WRITTEN!");
            }
            if (prop == XM_BATT_AUTHENTIC) {
                if (inval == 0U) m->fg_auth_zero_writes++;
                m->fg_auth[0] = inval;
            }
            else if (prop == XM_BATT_SLAVE_AUTHENTIC) {
                if (inval == 0U) m->fg_auth_zero_writes++;
                m->fg_auth[1] = inval;
            }
            else if (prop == XM_PROP_SMART_CHG) {
                if (m->smart_chg_writes < 16) m->smart_chg_write_log[m->smart_chg_writes] = inval;
                m->smart_chg_writes++;
                /* Simulate SM8550 ADSP: if NAV unsupported, 0x03 stays 0 while GLOBAL 0x11 sticks */
                uint32_t lo = inval & 0xFFFFU;
                if (m->smart_chg_nav_unsupported && (lo == 0x03U || lo == 0x02U)) {
                    /* firmware ignores NAV write */
                } else {
                    m->smart_chg_val = inval;
                }
            }
            else if (prop == XM_BATT_VDM_CMD_CHARGER_VERSION) { m->vdm_write_count++; m->uvdm_state = 1U; }
            else if (prop == XM_BATT_VDM_CMD_CHARGER_VOLTAGE) { m->vdm_write_count++; m->uvdm_state = 2U; }
            else if (prop == XM_BATT_VDM_CMD_CHARGER_TEMP)    { m->vdm_write_count++; m->uvdm_state = 3U; }
            else if (prop == XM_BATT_VDM_CMD_VERIFIED)        { m->vdm_write_count++; m->uvdm_state = 6U; }
            else if (prop == XM_BATT_VDM_CMD_REMOVE_COMP)     { m->vdm_write_count++; m->uvdm_state = 7U; }
            else if (prop == XM_BATT_PD_VERIFED) {
                m->pd_verified = inval;
                if (inval) { m->fastchg_mode = 1U; m->power_max = 120U; }
            } else if (prop == XM_BATT_KEYBOARD_PLUGIN) {
                m->kbd_plugin_writes++;
                m->kbd_plugin_val = inval;
            }
        }
        uint8_t rsp[24];
        memset(rsp, 0, sizeof(rsp));
        wr_le32(rsp + 0, PMIC_GLINK_OWNER_BATTMGR);
        wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
        wr_le32(rsp + 8, opcode);
        wr_le32(rsp + 12, prop);
        wr_le32(rsp + 16, val);
        wr_le32(rsp + 20, res);
        mock_push_rx(m, rsp, sizeof(rsp));
        return 0;
    }

    if (owner == PMIC_GLINK_OWNER_USBC_PAN && opcode == USBC_CMD_WRITE_REQ) {
        uint32_t cmd = rd_le32(buf + 12);
        if (cmd == ALTMODE_PAN_EN) m->pan_en_count++;
        if (cmd == ALTMODE_PAN_ACK) m->pan_ack_count++;
        uint8_t rsp[16];
        memset(rsp, 0, sizeof(rsp));
        wr_le32(rsp + 0, PMIC_GLINK_OWNER_USBC_PAN);
        wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
        wr_le32(rsp + 8, USBC_CMD_WRITE_REQ);
        wr_le32(rsp + 12, 0U);
        mock_push_rx(m, rsp, sizeof(rsp));
        return 0;
    }

    if (owner == PMIC_GLINK_OWNER_USBC && opcode == UC_UCSI_READ_BUF_REQ) {
        if (m->ucsi_first_read_ms == 0ULL) {
            m->ucsi_first_read_ms = m->now_ms;
        }
        uint32_t blen = m->buf_len ? m->buf_len : UCSI_BUF_V1_SIZE;
        uint32_t cci_out = m->cci;
        if ((cci_out & UCSI_CCI_BUSY) == 0U && m->pending_conn_change) {
            cci_out |= (1U << 1);
        }
        uint8_t rsp[12U + UCSI_BUF_V2_SIZE + 4U];
        memset(rsp, 0, sizeof(rsp));
        wr_le32(rsp + 0, PMIC_GLINK_OWNER_USBC);
        wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
        wr_le32(rsp + 8, UC_UCSI_READ_BUF_REQ);
        wr_le16(rsp + 12U + UCSI_OFF_VERSION, m->version);
        wr_le32(rsp + 12U + UCSI_OFF_CCI, cci_out);
        memcpy(rsp + 12U + UCSI_OFF_MESSAGE_IN, m->msg_in, sizeof(m->msg_in));
        wr_le32(rsp + 12U + blen, 0U);
        mock_push_rx(m, rsp, 12U + blen + 4U);
        return 0;
    }

    if (owner == PMIC_GLINK_OWNER_USBC && opcode == UC_UCSI_WRITE_BUF_REQ) {
        uint32_t exp_blen = m->buf_len ? m->buf_len : UCSI_BUF_V1_SIZE;
        if (len != 12U + exp_blen + 4U) {
            m->buf_len_violation = 1;
        }
        uint64_t ctrl = rd_le64(buf + 12U + UCSI_OFF_CONTROL);
        uint8_t cmd_id = (uint8_t)(ctrl & 0xFFU);
        if (m->cmd_count < 128) m->cmds[m->cmd_count++] = ctrl;

        if (m->awaiting_ack && cmd_id != UCSI_CMD_ACK_CC_CI && cmd_id != UCSI_CMD_PPM_RESET) {
            m->strict_ack_violation = 1;
            m->cci = UCSI_CCI_ERROR | UCSI_CCI_COMMAND_COMPLETE;
        } else if (cmd_id == UCSI_CMD_SET_NTFY_ENABLE && ctrl == UCSI_CMD_SET_NTFY_ENABLE &&
                   (m->cci & UCSI_CCI_RESET_COMPLETE)) {
            m->cci = UCSI_CCI_COMMAND_COMPLETE;
        } else if (cmd_id == UCSI_CMD_PPM_RESET) {
            m->reset_count++;
            m->awaiting_ack = 0;
            m->pending_conn_change = 0;
            m->cci = UCSI_CCI_RESET_COMPLETE;
        } else if (cmd_id == UCSI_CMD_CANCEL) {
            assert(m->cci == UCSI_CCI_BUSY);
            m->awaiting_ack = 1;
            m->cci = UCSI_CCI_CANCEL_COMPLETE;
        } else if (cmd_id == UCSI_CMD_ACK_CC_CI) {
            int ack_ci = (ctrl & UCSI_ACK_CONNECTOR_CHANGE) ? 1 : 0;
            int ack_cc = (ctrl & UCSI_ACK_COMMAND_COMPLETE) ? 1 : 0;
            if ((ack_cc && ack_ci) || (!ack_cc && !ack_ci) ||
                (ack_ci && !m->pending_conn_change) ||
                (ack_cc && !m->awaiting_ack)) {
                m->strict_ack_violation = 1;
                m->cci = UCSI_CCI_ERROR | UCSI_CCI_COMMAND_COMPLETE;
            } else if (ack_cc) {
                if (m->fail_page2_ack && m->get_pdos_count == 2) {
                    m->fail_page2_ack = 0;
                    return -1;
                }
                m->ack_cc_count++;
                m->awaiting_ack = 0;
                m->cci = UCSI_CCI_ACK_COMPLETE;
                memset(m->msg_in, 0, sizeof(m->msg_in));
                if (m->drop_page2_ack_resp && m->get_pdos_count == 2) {
                    m->drop_page2_ack_resp = 0;
                    return 0;
                }
            } else {
                m->ack_ci_count++;
                m->pending_conn_change = 0;
                if (m->rdo_on_ack) {
                    m->rdo = m->rdo_on_ack;
                    m->rdo_on_ack = 0U;
                }
                if (m->keep_conn_change_until_ack) {
                    m->conn_status &= 0xFFFF0000U;
                }
                m->cci = UCSI_CCI_ACK_COMPLETE;
            }
        } else if (cmd_id == UCSI_CMD_SET_NTFY_ENABLE) {
            m->ntfy_enable_seen++;
            if (m->raise_conn_change_on_ntfy2 && m->ntfy_enable_seen == 2) {
                m->pending_conn_change = 1;
            }
            m->awaiting_ack = 1;
            m->cci = UCSI_CCI_COMMAND_COMPLETE;
        } else if (cmd_id == UCSI_CMD_GET_CAPABILITY) {
            m->awaiting_ack = 1;
            memset(m->msg_in, 0, sizeof(m->msg_in));
            wr_le32(m->msg_in + 0, 0x00004146U);
            m->msg_in[4] = 1U;
            if (!m->zero_features) wr_le16(m->msg_in + 5, (uint16_t)(UCSI_CAP_PDO_DETAILS | UCSI_CAP_ALT_MODE_DETAILS));
            wr_le16(m->msg_in + 12, m->local_pd);
            m->cci = UCSI_CCI_COMMAND_COMPLETE | ((m->cap_len ? m->cap_len : 16U) << 8);
        } else if (cmd_id == UCSI_CMD_GET_CONNECTOR_CAP) {
            m->awaiting_ack = 1;
            memset(m->msg_in, 0, sizeof(m->msg_in));
            wr_le32(m->msg_in + 0, 0x000000FFU);
            m->cci = UCSI_CCI_COMMAND_COMPLETE | (4U << 8);
        } else if (cmd_id == UCSI_CMD_GET_CONNECTOR_STATUS) {
            m->awaiting_ack = 1;
            memset(m->msg_in, 0, sizeof(m->msg_in));
            wr_le32(m->msg_in + 0, m->conn_status);
            wr_le32(m->msg_in + 4, m->rdo);
            wr_le32(m->msg_in + 8, ((uint32_t)m->status_pd << 6) | 0x3fU);
            if (!m->keep_conn_change_until_ack) {
                m->conn_status &= 0xFFFF0000U; /* clear status-change bits on read */
            }
            m->cci = UCSI_CCI_COMMAND_COMPLETE | ((m->status_len ? m->status_len : 9U) << 8);
        } else if (cmd_id == UCSI_CMD_GET_PDOS) {
            uint32_t offset = (uint32_t)(ctrl >> 24) & 0xffU;
            int sink = !(ctrl & (1ULL << 23));
            int index = sink ? m->sink_reads : m->get_pdos_count;
            if (index < 8) m->pdo_sent_ms[sink][index] = m->now_ms;
            if (sink) {
                assert(ctrl == (offset ? 0x204010010ULL : 0x300010010ULL));
                m->sink_reads++;
                if (m->fail_sink_send) return -1;
                if (m->drop_sink) return 0;
            } else {
                assert(ctrl == (offset ? 0x604810010ULL : 0x700810010ULL));
                m->get_pdos_count++;
                if (m->drop_source) return 0;
            }
            assert(!m->pending_conn_change);
            m->awaiting_ack = 1;
            memset(m->msg_in, 0, sizeof(m->msg_in));
            uint32_t count = 0;
            uint32_t n = sink ? (uint32_t)m->sink_count : m->pdo_count;
            while (count < 4U && offset + count < n) {
                wr_le32(m->msg_in + count * 4U, (sink ? m->sink_pdos : m->pdos)[offset + count]);
                count++;
            }
            int malformed = sink ? m->bad_sink_page == (offset ? 2 : 1) : m->bad_pdo_length;
            m->cci = UCSI_CCI_COMMAND_COMPLETE | ((malformed ? 7U : count * 4U) << 8);
            if (sink ? m->reject_sink : (m->reject_pdos || (offset && m->reject_source_page2)))
                m->cci = UCSI_CCI_COMMAND_COMPLETE | UCSI_CCI_NOT_SUPPORTED;
            if (m->pdo_errors[sink]) {
                --m->pdo_errors[sink];
                m->cci = UCSI_CCI_COMMAND_COMPLETE | UCSI_CCI_ERROR;
            }
            if (m->busy_pdo_once) {
                m->busy_pdo_once = m->awaiting_ack = 0;
                m->cci = UCSI_CCI_BUSY;
            }
            if (!sink && m->drop_source_write_resp) {
                m->drop_source_write_resp = 0;
                return 0;
            }
        } else if (cmd_id == UCSI_CMD_GET_ERROR_STATUS) {
            assert(ctrl == 0x13ULL);
            m->error_reads++;
            m->awaiting_ack = 1;
            wr_le16(m->msg_in, m->reject_uor ? 0x0200U : 0x0800U);
            m->cci = UCSI_CCI_COMMAND_COMPLETE | (m->fail_get_error ? UCSI_CCI_ERROR : (2U << 8));
        } else if (cmd_id == UCSI_CMD_SET_POWER_LEVEL) {
            assert(ctrl == 0x00010014ULL);
            m->auto_power_count++;
            m->awaiting_ack = 1;
            m->cci = UCSI_CCI_COMMAND_COMPLETE;
            if (m->reject_auto == 1) m->cci |= UCSI_CCI_ERROR;
            if (m->reject_auto == 2) m->cci |= UCSI_CCI_NOT_SUPPORTED;
            if (m->drop_auto) return 0;
        } else if (cmd_id == UCSI_CMD_SET_UOR) {
            assert(ctrl == UCSI_CMD_SET_UOR_DFP(1U));
            m->set_uor_count++;
            m->set_uor_time_ms = m->now_ms;
            /* Partner switches from DFP (1) to UFP (2) */
            if (!m->reject_uor && !m->drop_uor)
                m->conn_status = (m->conn_status & ~(7U << 29)) | ((uint32_t)UCSI_PARTNER_UFP << 29);
            m->awaiting_ack = 1;
            m->cci = UCSI_CCI_COMMAND_COMPLETE;
            if (m->reject_uor) m->cci |= UCSI_CCI_ERROR;
            if (m->drop_uor) return 0;
        } else {
            m->cci = UCSI_CCI_ERROR | UCSI_CCI_COMMAND_COMPLETE;
        }

        uint8_t rsp[16];
        memset(rsp, 0, sizeof(rsp));
        wr_le32(rsp + 0, PMIC_GLINK_OWNER_USBC);
        wr_le32(rsp + 4, PMIC_GLINK_REQ_RESP);
        wr_le32(rsp + 8, UC_UCSI_WRITE_BUF_REQ);
        wr_le32(rsp + 12, 0U);
        mock_push_rx(m, rsp, sizeof(rsp));
        return 0;
    }

    return -1;
}

static uint64_t mock_now(void *ctx) {
    return ((MockEnv *)ctx)->now_ms;
}

static void init_ops(BM_IO_OPS *ops, MockEnv *m) {
    memset(ops, 0, sizeof(*ops));
    ops->ctx      = m;
    ops->send_pkt = mock_send;
    ops->now_ms   = mock_now;
}

/* Pump the non-blocking reactor forward by advancing virtual clock step by step */
static void pump_reactor(BM_CLIENT *cli, MockEnv *m, WINSHENG_BATTMGR_SNAPSHOT *snap,
                         uint64_t duration_ms, int *snap_updates) {
    uint64_t end_ms = m->now_ms + duration_ms;
    for (int guard = 0; guard < 20000; guard++) {
        while (m->rx_head != m->rx_tail) {
            uint8_t pkt[640];
            uint32_t n = m->rx_len[m->rx_head];
            memcpy(pkt, m->rx_q[m->rx_head], n);
            m->rx_head = (m->rx_head + 1) % MOCK_RX_CAP;
            bm_reactor_on_packet(cli, pkt, n, m->now_ms);
        }
        int upd = 0;
        uint32_t w = bm_reactor_tick(cli, snap, m->now_ms, m->display_off, &upd);
        if (upd && snap_updates) (*snap_updates)++;
        if (m->rx_head != m->rx_tail) continue;
        if (m->now_ms >= end_ms) break;
        uint64_t step = (w > 0U) ? (uint64_t)w : 1ULL;
        if (m->now_ms + step > end_ms) step = end_ms - m->now_ms;
        m->now_ms += step;
    }
}

/* ============================================================================
 * Test 1: Strict UCSI 6.5.4 init (528B & 48B), NO proactive PAN_EN, unsolicited PAN ACK
 * ========================================================================== */
static void test_ucsi_strict_654_and_no_pan_en(void) {
    MockEnv m;
    memset(&m, 0, sizeof(m));
    m.version = 0x0200U;
    m.buf_len = UCSI_BUF_V2_SIZE;
    m.cci     = UCSI_CCI_RESET_COMPLETE;
    m.conn_status = 0x0000C123U;
    m.fg_auth[0] = 1U;
    m.fg_auth[1] = 1U;

    BM_IO_OPS ops;
    init_ops(&ops, &m);
    BM_CLIENT cli;
    bm_client_init(&cli, &ops);
    bm_reactor_start(&cli, m.now_ms);

    WINSHENG_BATTMGR_SNAPSHOT snap;
    memset(&snap, 0, sizeof(snap));
    pump_reactor(&cli, &m, &snap, 200ULL, NULL);

    assert(m.strict_ack_violation == 0);
    assert(m.buf_len_violation == 0);
    assert(m.pan_en_count == 0); /* NEVER proactively write ALTMODE_PAN_EN */
    assert(m.reset_count == 1);
    assert(cli.ucsi_ready == 1);
    assert(cli.ucsi_version == 0x0200U);
    assert(cli.ucsi_buf_len == UCSI_BUF_V2_SIZE);
    assert(cli.ucsi_num_connectors == 1U);
    assert(cli.ucsi_last_conn_cap == 0x000000FFU);
    assert(cli.ucsi_last_conn_stat == 0x0000C123U);
    assert(m.cmd_count == 12);
    assert(m.cmds[0] == UCSI_CMD_SET_NTFY_ENABLE);
    assert(m.cmds[1] == UCSI_CMD_PPM_RESET);
    assert(m.cmds[2] == (UCSI_CMD_SET_NTFY_ENABLE | UCSI_NTFY_CMD_COMPLETE | UCSI_NTFY_ERROR));
    assert(m.cmds[3] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_COMMAND_COMPLETE));
    assert(m.cmds[8] == (UCSI_CMD_GET_CONNECTOR_STATUS | (1ULL << 16)));
    assert(m.cmds[9] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_COMMAND_COMPLETE));
    assert(m.cmds[10] == (UCSI_CMD_SET_NTFY_ENABLE | bm_ucsi_supported_ntfy(0x0200U, cli.ucsi_features)));
    assert(m.cmds[11] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_COMMAND_COMPLETE));
    assert(m.ack_cc_count == 5);
    assert(m.ack_ci_count == 0);

    /* Async connector change via [UCSI-IND]: must issue GET_CONNECTOR_STATUS + ACK_CC, then separate ACK_CI */
    m.pending_conn_change = 1;
    m.cci = 0U;
    mock_push_ucsi_ind(&m);
    pump_reactor(&cli, &m, &snap, 50ULL, NULL);
    assert(m.strict_ack_violation == 0);
    assert(m.pending_conn_change == 0);
    assert(m.cmd_count == 17);
    assert(m.cmds[12] == (UCSI_CMD_GET_CONNECTOR_STATUS | (1ULL << 16)));
    assert(m.cmds[13] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_COMMAND_COMPLETE));
    assert(m.cmds[14] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_CONNECTOR_CHANGE));
    assert(m.cmds[15] == (UCSI_CMD_GET_CONNECTOR_STATUS | (1ULL << 16)));
    assert(m.cmds[16] == (UCSI_CMD_ACK_CC_CI | UCSI_ACK_COMMAND_COMPLETE));
    assert(m.ack_cc_count == 7);
    assert(m.ack_ci_count == 1);

    /* Unsolicited Altmode PAN indication still gets cleanly ACKed */
    mock_push_pan_ind(&m, 0U);
    pump_reactor(&cli, &m, &snap, 50ULL, NULL);
    assert(m.pan_ack_count == 1);

    /* UCSI_CCI_BUSY masks connector bits: ZERO commands emitted */
    m.cci = UCSI_CCI_BUSY | (1U << 1);
    mock_push_ucsi_ind(&m);
    pump_reactor(&cli, &m, &snap, 50ULL, NULL);
    assert(m.cmd_count == 17);
    assert(m.strict_ack_violation == 0);

    /* Also test 48B buffer (v1.1 & mismatched v2.0) + init pending connector drain */
    const uint16_t vers[2] = { 0x0110U, 0x0200U };
    for (int i = 0; i < 2; i++) {
        memset(&m, 0, sizeof(m));
        m.version = vers[i];
        m.buf_len = UCSI_BUF_V1_SIZE;
        m.raise_conn_change_on_ntfy2 = 1;
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        pump_reactor(&cli, &m, &snap, 200ULL, NULL);
        assert(m.strict_ack_violation == 0);
        assert(m.buf_len_violation == 0);
        assert(cli.ucsi_ready == 1);
        assert(cli.ucsi_buf_len == UCSI_BUF_V1_SIZE);
        assert(m.pending_conn_change == 0);
        assert(m.ack_cc_count == 7);
        assert(m.ack_ci_count == 1);
    }
}

/* ============================================================================
 * Test 2: Full 120W MiPPS End-to-End Ordering + Concurrent UCSI IND + Non-Fatal Reverse
 * ========================================================================== */
static void test_mipps_120w_full_ordering_and_concurrent_ucsi(void) {
    for (int fail_rev = 0; fail_rev < 2; fail_rev++) {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.usb_type = WINSHENG_USB_TYPE_SDP;       /* Real Xiaomi firmware reports UsbType=1 while RealType=6! */
        m.usb_adap_type = WINSHENG_USB_TYPE_PD;
        m.usb_ulim_ua = 1200000U;
        m.real_type = 0U;                          /* Boot #2 scenario: starts Type-C 3.0A, NOT PD yet */
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_TYPEC_3_0A, 1, 0, 0, 0, 0);
        m.fg_auth[0] = 0U;
        m.fg_auth[1] = 0U;
        m.pdo2 = 0x00019096U;
        m.svid = XM_MIPPS_SVID;
        m.svid_requires_host_role = 1;             /* SVID only visible AFTER UCSI SET_UOR(DFP)! */
        m.adapter_id = 0x01020304U;
        m.fail_reverse_auth = fail_rev;
        m.inject_ind_on_vdm4 = 1;                  /* Inject UCSI connector change right during VDM4! */
        m.pdo_count = 2U;
        m.pdos[0] = 0x0001912cU;
        m.pdos[1] = 0xC0DC213CU;

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_set_fixed_seed(&cli, 2);        /* Uses kTestMippsKey2 */
        bm_reactor_start(&cli, m.now_ms);

        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        /* Run 4000ms: Dual-FG auth (FG1 1.4s + FG2 1.4s + 0.5s settle) must finish,
         * while MiPPS MUST NOT start yet because opmode==5 (Type-C 3.0A, not PD)! */
        pump_reactor(&cli, &m, &snap, 4000ULL, NULL);
        assert(cli.fg_auth_done == 1);
        assert(m.fg_auth[0] == 1U && m.fg_auth[1] == 1U);
        assert(m.set_uor_count == 0);
        assert(m.vdm_write_count == 0);
        assert(m.icl_write_count == 0);            /* NEVER touch ICL on PD/Type-C! */

        /* Now charger finishes PD negotiation: opmode=3 (PD), partner=1 (DFP) */
        m.real_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.pending_conn_change = 1;
        mock_push_ucsi_ind(&m);

        /* Run 6000ms: must execute PDO2 -> SET_UOR(DFP) -> 200ms -> SVID(0x2717) -> VDM 1..5 ->
         * Reverse(8) -> RemoveComp -> PdVerified=1, AND concurrently ACK the injected UCSI IND! */
        pump_reactor(&cli, &m, &snap, 6000ULL, NULL);
        assert(m.strict_ack_violation == 0);
        assert(m.pdo2_read_count >= 1U);
        assert(cli.ucsi_partner_pdo_count == 2U);
        assert(cli.ucsi_partner_pdos[0] == 0x0001912cU);
        assert((cli.ucsi_partner_pdos[1] >> 30) == 3U); /* PPS/APDO advertised */
        assert(m.set_uor_count == 1);
        assert(m.svid_read_count >= 1U);
        /* Verify SVID read waited at least 200ms after SET_UOR Host swap! */
        assert(m.first_svid_read_ms >= m.set_uor_time_ms + 200ULL);
        assert(m.pending_conn_change == 0);        /* Concurrent UCSI IND during VDM4 was ACKed! */
        assert(m.ack_ci_count >= 2);
        assert(m.pd_verified == 1U);
        assert(m.fastchg_mode == 1U);
        assert(snap.PdVerified == 1U);
        assert(snap.PowerMaxW == 120U);
        assert(m.reverse_auth_matched == 1);
        assert(cli.mipps_rev_ok == (fail_rev ? 0 : 1));
        assert(m.icl_write_count == 0);
    }
}

/* ============================================================================
 * Test 3: PDO2==0 exits without SET_UOR; Non-Xiaomi SVID exits without VDM
 * ========================================================================== */
static void test_pdo2_zero_and_non_xiaomi_svid_guards(void) {
    /* Case A: PDO2 == 0 -> 5 tries, ZERO SET_UOR, ZERO VDM */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.real_type = WINSHENG_USB_TYPE_PD;
        m.usb_adap_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.pdo2 = 0U;
        m.svid = XM_MIPPS_SVID;

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        pump_reactor(&cli, &m, &snap, 5000ULL, NULL);
        assert(m.pdo2_read_count >= 5U);
        assert(m.set_uor_count == 0);
        assert(m.vdm_write_count == 0);
        assert(cli.auth_state == AUTH_ST_IDLE);
    }

    /* Case B: PDO2 != 0, SVID == 0x1234 -> SET_UOR allowed, ZERO VDM writes */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.real_type = WINSHENG_USB_TYPE_PD;
        m.usb_adap_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.pdo2 = 0x00019096U;
        m.svid = 0x1234U;

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        pump_reactor(&cli, &m, &snap, 3000ULL, NULL);
        assert(m.set_uor_count == 1);
        assert(m.svid_read_count >= 1U);
        assert(m.vdm_write_count == 0);
        assert(m.pd_verified == 0U);
        assert(cli.auth_state == AUTH_ST_IDLE);
    }
}

/* ============================================================================
 * Test 4: Mid-MiPPS Disconnect Cancellation & Clean Replug Authentication
 * ========================================================================== */
static void test_disconnect_cancellation_and_replug(void) {
    MockEnv m;
    memset(&m, 0, sizeof(m));
    m.version = 0x0200U;
    m.buf_len = UCSI_BUF_V2_SIZE;
    m.usb_online = 1U;
    m.real_type = WINSHENG_USB_TYPE_PD_PPS;
    m.usb_adap_type = WINSHENG_USB_TYPE_PD_PPS;
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);
    m.fg_auth[0] = 1U;
    m.fg_auth[1] = 1U;
    m.pdo2 = 0x00019096U;
    m.svid = XM_MIPPS_SVID;
    m.adapter_id = 0xCAFEBABEU;
    m.inject_disconnect_on_vdm4 = 1;

    BM_IO_OPS ops;
    init_ops(&ops, &m);
    BM_CLIENT cli;
    bm_client_init(&cli, &ops);
    bm_reactor_set_fixed_seed(&cli, 2);
    bm_reactor_start(&cli, m.now_ms);
    WINSHENG_BATTMGR_SNAPSHOT snap;
    memset(&snap, 0, sizeof(snap));

    pump_reactor(&cli, &m, &snap, 2000ULL, NULL);
    assert(cli.ucsi_connected == 0U);
    assert(cli.auth_state == AUTH_ST_IDLE);
    assert(m.pd_verified == 0U);

    /* Replug charger -> fresh attach_gen -> completes full 120W MiPPS cleanly! */
    m.usb_online = 1U;
    m.uvdm_state = 0U;
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, UCSI_CONSTAT_CHANGE_CONNECT);
    m.pending_conn_change = 1;
    mock_push_ucsi_ind(&m);

    pump_reactor(&cli, &m, &snap, 5000ULL, NULL);
    assert(m.strict_ack_violation == 0);
    assert(m.pd_verified == 1U);
    assert(snap.PdVerified == 1U);
    assert(snap.PowerMaxW == 120U);
}

/* ============================================================================
 * Test 5: Host SDP/CDP ICL Policy, Stale Retention on Timeout/Error, Keyboard Coalescing
 * ========================================================================== */
static void test_sdp_cdp_icl_stale_retention_and_kbd(void) {
    /* SDP -> 900mA, max 3 attempts if firmware doesn't reflect */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.usb_type = WINSHENG_USB_TYPE_SDP;
        m.usb_adap_type = WINSHENG_USB_TYPE_SDP;
        m.real_type = WINSHENG_USB_TYPE_SDP;
        m.usb_ulim_ua = 500000U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_DEFAULT, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.icl_reflect_write = 0; /* force retries to verify 3-try cap */

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        pump_reactor(&cli, &m, &snap, 25000ULL, NULL);
        assert(m.icl_write_count == 3);
        assert(m.last_icl_written_ua == 900000U);
        assert(m.set_uor_count == 0);
    }

    /* CDP -> 1500mA once when reflected */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.usb_type = WINSHENG_USB_TYPE_CDP;
        m.usb_adap_type = WINSHENG_USB_TYPE_CDP;
        m.real_type = WINSHENG_USB_TYPE_CDP;
        m.usb_ulim_ua = 500000U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_BC, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.icl_reflect_write = 1;
        m.input_suspend = 1U;

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        /* Queue rapid keyboard toggles -> coalesced to final state (1) */
        bm_reactor_set_keyboard_plugin(&cli, 0);
        bm_reactor_set_keyboard_plugin(&cli, 1);

        pump_reactor(&cli, &m, &snap, 12000ULL, NULL);
        assert(m.icl_write_count == 1);
        assert(m.last_icl_written_ua == 1500000U);
        assert(m.kbd_plugin_writes == 1);
        assert(m.kbd_plugin_val == 1U);
        assert(cli.input_suspend == 1U);
        assert(snap.VoltageMv == 4120U);
        assert(snap.CurrentMa == 1500);

        /* Now inject timeout on VOLT_NOW and error on CURR_NOW -> must retain 4120mV / 1500mA! */
        m.drop_volt_prop = 1;
        m.error_curr_prop = 1;
        bm_reactor_request_refresh(&cli, 0);
        int updates = 0;
        pump_reactor(&cli, &m, &snap, 3500ULL, &updates);
        assert(updates >= 1);
        assert(cli.bm_timeout_count >= 1U);
        assert(cli.bm_err_count >= 2U);
        assert(snap.VoltageMv == 4120U);
        assert(snap.CurrentMa == 1500);
    }
}

/* A busy GLINK transport can leave a legacy ICL request queued during PD entry. */
static void test_sdp_cdp_icl_retry_during_pd_entry(void) {
    for (int cdp = 0; cdp < 2; ++cdp) {
        for (int scenario = 0; scenario < 3; ++scenario) {
            MockEnv m = {0};
            BM_IO_OPS ops;
            BM_CLIENT cli;
            WINSHENG_BATTMGR_SNAPSHOT snap = {0};
            m.version = 0x0110U;
            m.buf_len = UCSI_BUF_V1_SIZE;
            m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
            m.usb_type = m.real_type = m.usb_adap_type = cdp ? WINSHENG_USB_TYPE_CDP : WINSHENG_USB_TYPE_SDP;
            m.conn_status = make_conn_status(cdp ? UCSI_PWR_OPMODE_BC : UCSI_PWR_OPMODE_DEFAULT,
                                             1, 0, 1, UCSI_PARTNER_DFP, 0);
            m.usb_ulim_ua = 500000U;
            m.icl_reflect_write = 1;
            m.icl_fail_once = 1;
            /* Retry on an unchanged port, during the status query, or after PD confirmation. */
            m.icl_switch_to_pd = scenario != 0;
            if (scenario == 2) m.icl_wait_for_pd = &cli;
            init_ops(&ops, &m);
            bm_client_init(&cli, &ops);
            bm_reactor_start(&cli, 0);
            pump_reactor(&cli, &m, &snap, 16000ULL, NULL);
            assert(!m.icl_fail_once && !cli.icl_pending_ua);
            if (scenario == 0) {
                assert(m.icl_write_count == 1);
                assert(m.last_icl_written_ua == (cdp ? 1500000U : 900000U));
            } else {
                assert(cli.ucsi_power_op_mode == UCSI_PWR_OPMODE_PD);
                assert(m.icl_write_count == 0);
            }
        }
    }
}

/* ============================================================================
 * Test 6: Dual-FG Capacity Rounding, VDM Packing & RFC 2104 HMAC-SHA256
 * ========================================================================== */
static void test_dual_fg_and_vdm_crypto(void) {
    assert(bm_compute_dual_fg_percent(66000, 4627000, 72000, 4674000, 0, 1) == 1U);
    assert(bm_compute_dual_fg_percent(4627000, 4627000, 4674000, 4674000, 0, 1) == 100U);

    uint8_t be[16] = { 0,1,2,3, 4,5,6,7, 8,9,10,11, 12,13,14,15 };
    uint8_t wire[16], rt[16];
    bm_vdm_pack_be16_to_wire(be, wire);
    assert(wire[0] == 3 && wire[3] == 0);
    bm_vdm_unpack_wire_to_be16(wire, rt);
    assert(memcmp(be, rt, 16) == 0);

    uint8_t dig[32];
    bm_hmac_sha256((const uint8_t *)"key", 3, (const uint8_t *)"The quick brown fox jumps over the lazy dog", 43, dig);
    const uint8_t exp[32] = {
        0xf7,0xbc,0x83,0xf4,0x30,0x53,0x84,0x24,0xb1,0x32,0x98,0xe6,0xaa,0x6f,0xb1,0x43,
        0xef,0x4d,0x59,0xa1,0x49,0x46,0x17,0x59,0x97,0x47,0x9d,0xbc,0x2d,0x1a,0x3c,0xd8
    };
    assert(memcmp(dig, exp, 32) == 0);
}

/* ============================================================================
 * Test 7: UniXNU-sheng#174 AC Debounce, Non-PD Wattage, Health/SOH, NOTIF format
 * ========================================================================== */
static void test_pr174_ac_debounce_nonpd_watts_health_soh(void) {
    /* 1. Direct unit check of non-PD wattage sanity (UniXNU-sheng#147) */
    {
        WINSHENG_BATTMGR_SNAPSHOT ws;
        memset(&ws, 0, sizeof(ws));
        ws.UsbOnline = 1U;
        ws.RealType = WINSHENG_USB_TYPE_SDP; ws.UsbVoltageMv = 5000U; ws.UsbCurrentMa = 900U; ws.UsbInputLimitMa = 900U;
        assert(bm_compute_adapter_watts(&ws, 33U) == 5U);
        ws.RealType = WINSHENG_USB_TYPE_DCP; ws.UsbVoltageMv = 5000U; ws.UsbCurrentMa = 0U; ws.UsbInputLimitMa = 2000U;
        assert(bm_compute_adapter_watts(&ws, 33U) == 10U);
        ws.RealType = WINSHENG_USB_TYPE_PD_PPS; ws.UsbVoltageMv = 9000U; ws.UsbCurrentMa = 1000U; ws.UsbInputLimitMa = 3000U;
        assert(bm_compute_adapter_watts(&ws, 120U) == 120U);
        ws.RealType = WINSHENG_USB_TYPE_PD; ws.UsbVoltageMv = 9000U; ws.UsbCurrentMa = 2000U; ws.UsbInputLimitMa = 3000U;
        assert(bm_compute_adapter_watts(&ws, 0U) == 27U);
        ws.UsbInputLimitMa = 0U;
        assert(bm_compute_adapter_watts(&ws, 0U) == 18U);
    }

    /* 2. Live reactor test: NOTIF wire format, Health/SOH, Non-PD wattage, AC debounce */
    MockEnv m;
    memset(&m, 0, sizeof(m));
    m.version = 0x0200U;
    m.buf_len = UCSI_BUF_V2_SIZE;
    m.usb_online = 1U;
    m.usb_type = WINSHENG_USB_TYPE_SDP;
    m.usb_adap_type = WINSHENG_USB_TYPE_SDP;
    m.real_type = WINSHENG_USB_TYPE_SDP;
    m.usb_volt_override_uv = 5000000U;
    m.usb_curr_override_ua = 900000U;
    m.usb_ulim_ua = 900000U;
    m.power_max = 33U; /* stale firmware 33W on 5V Mac USB */
    m.batt_health = 1U; /* Good */
    m.batt_soh = 94U;
    m.fg_auth[0] = 1U;
    m.fg_auth[1] = 1U;
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_DEFAULT, 1, 0, 1, UCSI_PARTNER_DFP, 0);

    BM_IO_OPS ops;
    init_ops(&ops, &m);
    BM_CLIENT cli;
    bm_client_init(&cli, &ops);
    bm_reactor_start(&cli, m.now_ms);
    WINSHENG_BATTMGR_SNAPSHOT snap;
    memset(&snap, 0, sizeof(snap));

    pump_reactor(&cli, &m, &snap, 2000ULL, NULL);
    assert(m.notif_req_count >= 1);
    assert(m.notif_req_bad == 0);
    assert(m.input_suspend_write_count == 0);
    assert(snap.Version == WINSHENG_BATTMGR_VERSION);
    assert(snap.UsbOnline == 1U);
    assert(snap.PowerMaxW == 5U); /* 5V * 0.9A = 4.5W -> 5W, overriding stale 33W */
    assert((snap.ValidMask & WINSHENG_BM_VALID_HEALTH) != 0U);
    assert(snap.Health == 1U);
    assert(snap.SohPercent == 94U);

    /* Transient 1->0 glitch without UCSI disconnect: first read MUST hold UsbOnline==1 */
    m.usb_online = 0U;
    bm_reactor_request_refresh(&cli, 0);
    pump_reactor(&cli, &m, &snap, 200ULL, NULL);
    assert(snap.UsbOnline == 1U);
    assert(cli.ac_zero_streak == 1U);

    /* Recovers before 2nd confirmation -> clears debounce, stays online */
    m.usb_online = 1U;
    pump_reactor(&cli, &m, &snap, 600ULL, NULL);
    assert(snap.UsbOnline == 1U);
    assert(cli.ac_zero_streak == 0U);

    /* Real dropout without UCSI disconnect -> confirmed after 2 spaced (>=450ms) reads */
    m.usb_online = 0U;
    bm_reactor_request_refresh(&cli, 0);
    pump_reactor(&cli, &m, &snap, 200ULL, NULL);
    assert(snap.UsbOnline == 1U);
    pump_reactor(&cli, &m, &snap, 650ULL, NULL);
    assert(snap.UsbOnline == 0U);

    /* Immediate 0->1 recovery on next refresh */
    m.usb_online = 1U;
    bm_reactor_request_refresh(&cli, 0);
    pump_reactor(&cli, &m, &snap, 200ULL, NULL);
    assert(snap.UsbOnline == 1U);

    /* Explicit UCSI disconnect bypasses debounce immediately */
    m.usb_online = 0U;
    m.conn_status = make_conn_status(0, 0, 0, 0, 0, UCSI_CONSTAT_CHANGE_CONNECT);
    m.pending_conn_change = 1;
    mock_push_ucsi_ind(&m);
    pump_reactor(&cli, &m, &snap, 200ULL, NULL);
    assert(cli.ucsi_connected == 0U);
    assert(snap.UsbOnline == 0U);
}

/* ============================================================================
 * Test 8: UniXNU-sheng#174 SM8550 smart_chg (0x70) Opt-In Bypass State Machine
 * ========================================================================== */
static void test_pr174_smart_chg_bypass_state_machine(void) {
    /* Case A: Default (charge_limit_pct == 0) -> ZERO writes to 0x70 */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));
        pump_reactor(&cli, &m, &snap, 3000ULL, NULL);
        assert(m.smart_chg_writes == 0);
        assert(snap.ChargeInhibited == 0U);
    }

    /* Case B: NAV unsupported -> auto-fallback to GLOBAL (0x11), ChargeInhibited honest,
     *         zero writes across unplug/replug, re-apply on ADSP reset, supersede 80->85, two-stage disable */
    {
        MockEnv m;
        memset(&m, 0, sizeof(m));
        m.version = 0x0200U;
        m.buf_len = UCSI_BUF_V2_SIZE;
        m.usb_online = 1U;
        m.fg_auth[0] = 1U;
        m.fg_auth[1] = 1U;
        m.smart_chg_nav_unsupported = 1;
        m.batt_curr_override_en = 1;
        m.batt_curr_override_ua = -50000; /* +50mA <= 150mA => ChargeInhibited = 1 */
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);

        BM_IO_OPS ops;
        init_ops(&ops, &m);
        BM_CLIENT cli;
        bm_client_init(&cli, &ops);
        bm_reactor_set_charge_limit(&cli, 80U);
        bm_reactor_start(&cli, m.now_ms);
        WINSHENG_BATTMGR_SNAPSHOT snap;
        memset(&snap, 0, sizeof(snap));

        pump_reactor(&cli, &m, &snap, 4000ULL, NULL);
        /* Tried NAV (80<<16)|0x03 first, read back 0, fell back to GLOBAL (80<<16)|0x11 */
        assert(m.smart_chg_writes == 2);
        assert(m.smart_chg_write_log[0] == ((80U << 16) | 0x03U));
        assert(m.smart_chg_write_log[1] == ((80U << 16) | 0x11U));
        assert(m.smart_chg_val == ((80U << 16) | 0x11U));
        assert(snap.SmartChgRaw == ((80U << 16) | 0x11U));
        /* Below threshold (65% < 80%): ChargeInhibited must stay 0 even at +50mA */
        assert(snap.Percent < 80U);
        assert(snap.ChargeInhibited == 0U);

        /* At/above threshold (82% >= 80%) and <= 150mA -> ChargeInhibited == 1 */
        m.fg1_rm_override = 3800000U;
        m.fg2_rm_override = 3850000U;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(snap.Percent >= 80U);
        assert(snap.ChargeInhibited == 1U);

        /* When actively charging (+1500mA > 150mA), ChargeInhibited must be 0 even >= 80% */
        m.batt_curr_override_ua = -1500000;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(snap.ChargeInhibited == 0U);
        assert(m.smart_chg_writes == 2);

        /* Unplug & replug: ZERO extra smart_chg writes! */
        m.usb_online = 0U;
        m.conn_status = make_conn_status(0, 0, 0, 0, 0, UCSI_CONSTAT_CHANGE_CONNECT);
        m.pending_conn_change = 1;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 1000ULL, NULL);
        assert(snap.UsbOnline == 0U);
        assert(m.smart_chg_writes == 2);

        m.usb_online = 1U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, UCSI_CONSTAT_CHANGE_CONNECT);
        m.pending_conn_change = 1;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 1000ULL, NULL);
        assert(snap.UsbOnline == 1U);
        assert(m.smart_chg_writes == 2);

        /* ADSP resets smart_chg to 0 while online -> re-applies once (using cached GLOBAL mode) */
        m.smart_chg_val = 0U;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 2000ULL, NULL);
        assert(m.smart_chg_writes == 3);
        assert(m.smart_chg_write_log[2] == ((80U << 16) | 0x11U));
        assert(m.smart_chg_val == ((80U << 16) | 0x11U));

        /* Update threshold 80 -> 85 */
        bm_reactor_set_charge_limit(&cli, 85U);
        pump_reactor(&cli, &m, &snap, 2000ULL, NULL);
        assert(m.smart_chg_writes == 4);
        assert(m.smart_chg_write_log[3] == ((85U << 16) | 0x11U));

        /* Two-stage disable: 0x10 (GLOBAL disable) then 0x00 (clear) */
        bm_reactor_set_charge_limit(&cli, 0U);
        pump_reactor(&cli, &m, &snap, 2500ULL, NULL);
        assert(m.smart_chg_writes == 6);
        assert(m.smart_chg_write_log[4] == 0x10U);
        assert(m.smart_chg_write_log[5] == 0x00U);
        assert(m.smart_chg_val == 0U);
        assert(snap.ChargeInhibited == 0U);
    }
}

/* ============================================================================
 * Test 9: FG1 Delay / Never-Write-0 / Late Retry + UCSI Delay + Latch Dedup
 * ========================================================================== */
static void test_fg1_delay_no_zero_write_late_retry_and_ucsi_delay_latch(void) {
    /* 1. UCSI 1.10 with features==0 preserves full base notification mask (UniXNU QcomUcsi.h) */
    assert(bm_ucsi_supported_ntfy(0x0110U, 0x0000U) == 0xdbe70000ULL);
    assert(bm_ucsi_supported_ntfy(0x0200U, 0x0000U) == (0xdbe70000ULL | UCSI_NTFY_SINK_PATH_STS_CHANGE));

    /* 2. Delayed UCSI start (1500ms), delayed FG1 start (2500ms), FG1 mismatch never writes 0,
     *    late retry recovers FG1 cleanly, and connect_change_latched deduplicates attach_gen. */
    MockEnv m;
    memset(&m, 0, sizeof(m));
    m.now_ms = 100ULL;
    m.version = 0x0200U;
    m.buf_len = UCSI_BUF_V2_SIZE;
    m.usb_online = 0U;
    m.fg_auth[0] = 0U;
    m.fg_auth[1] = 0U;
    m.fg1_corrupt_left = 10; /* Fail all 10 boot-time FG1 attempts; 11th (late retry) succeeds */
    m.keep_conn_change_until_ack = 1;
    m.conn_status = make_conn_status(0, 0, 0, 0, 0, 0);

    BM_IO_OPS ops;
    init_ops(&ops, &m);
    BM_CLIENT cli;
    bm_client_init(&cli, &ops);
    bm_reactor_set_fixed_seed(&cli, 7);
    bm_reactor_set_ucsi_delay(&cli, 1500U);
    bm_reactor_set_fg_init_delay(&cli, 2500U);
    bm_reactor_start(&cli, m.now_ms);
    WINSHENG_BATTMGR_SNAPSHOT snap;
    memset(&snap, 0, sizeof(snap));

    /* At +1200ms: battmgr refresh has already run, UCSI has NOT started yet, FG1 has NOT started yet */
    pump_reactor(&cli, &m, &snap, 1200ULL, NULL);
    assert(m.ucsi_first_read_ms == 0ULL);
    assert(m.fg1_first_digest_ms == 0ULL);
    assert(snap.Percent == 65U);

    /* Advance past 1500ms and 2500ms (10 failed FG1 tries x 1600ms + 500ms settle + 1400ms FG2 = ~20.4s):
     * UCSI starts >= 1600ms, FG1 starts >= 2600ms, NEVER writes 0, and FG2 still succeeds! */
    pump_reactor(&cli, &m, &snap, 21000ULL, NULL);
    assert(m.ucsi_first_read_ms >= 1600ULL);
    assert(m.fg1_first_digest_ms >= 2600ULL);
    assert(m.fg_auth_zero_writes == 0);
    assert(m.fg_auth[0] == 0U);
    assert(m.fg_auth[1] == 1U);
    assert(cli.fg_failed[0] == 1U);

    /* Attach charger with persistent CONNECT_CHANGE until ACK_CI:
     *  - attach_gen bumps by EXACTLY 1 (not 2!)
     *  - late FG1 retry fires and recovers FG1 (fg1_corrupt_left == 0 now)! */
    uint32_t gen_before = cli.attach_gen;
    m.usb_online = 1U;
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, UCSI_CONSTAT_CHANGE_CONNECT);
    m.pending_conn_change = 1;
    mock_push_ucsi_ind(&m);

    pump_reactor(&cli, &m, &snap, 5000ULL, NULL);
    assert(m.strict_ack_violation == 0);
    assert(cli.attach_gen == gen_before + 1U);
    assert(m.fg_auth_zero_writes == 0);
    assert(m.fg_auth[0] == 1U);
    assert(m.fg_auth[1] == 1U);
    assert(snap.Authentic == 1U);
    assert(snap.SlaveAuthentic == 1U);
}

static void test_power_poll_caps_and_adaptive_pump_timer(void) {
    /* 1. Idle GLink poll cap: in-flight RPCs always stay fast (5ms); busy state machines stay 20ms */
    assert(bm_compute_idle_poll_cap_ms(1, 0, 0, 0) == 5U);
    assert(bm_compute_idle_poll_cap_ms(1, 0, 1, 1) == 5U);
    assert(bm_compute_idle_poll_cap_ms(0, 1, 0, 0) == 20U);
    assert(bm_compute_idle_poll_cap_ms(0, 1, 1, 1) == 20U);

    /* 2. With verified hardware IPCC LPASS IRQ: 5s screen-on, 30s screen-off */
    assert(bm_compute_idle_poll_cap_ms(0, 0, 0, 1) == 5000U);
    assert(bm_compute_idle_poll_cap_ms(0, 0, 1, 1) == 30000U);

    /* 3. Without ACPI IPCC IRQ (older UEFI fallback): 500ms screen-on, 2000ms screen-off */
    assert(bm_compute_idle_poll_cap_ms(0, 0, 0, 0) == 500U);
    assert(bm_compute_idle_poll_cap_ms(0, 0, 1, 0) == 2000U);

    /* 4. Audio DMA pump timer (no IPCC IRQ):
     *    2ms chunks (384B @ 192B/ms) x 4 in-flight -> 3ms full, 2ms @ 3, 1.5ms @ 2, 1ms underrun shield */
    assert(bm_compute_pump_wait_100ns(384U, 192U, 4U, 4U, 0) == 30000LL);
    assert(bm_compute_pump_wait_100ns(384U, 192U, 3U, 4U, 0) == 20000LL);
    assert(bm_compute_pump_wait_100ns(384U, 192U, 2U, 4U, 0) == 15000LL);
    assert(bm_compute_pump_wait_100ns(384U, 192U, 1U, 4U, 0) == 10000LL);
    assert(bm_compute_pump_wait_100ns(384U, 192U, 0U, 4U, 0) == 10000LL);

    /*    5ms chunks (960B) x 2 in-flight -> 3.5ms full, 1ms shield */
    assert(bm_compute_pump_wait_100ns(960U, 192U, 2U, 2U, 0) == 35000LL);
    assert(bm_compute_pump_wait_100ns(960U, 192U, 1U, 2U, 0) == 10000LL);

    /*    10ms chunks (1920B) x 2 in-flight -> 5.0ms full (clamped), 1ms shield */
    assert(bm_compute_pump_wait_100ns(1920U, 192U, 2U, 2U, 0) == 50000LL);
    assert(bm_compute_pump_wait_100ns(1920U, 192U, 1U, 2U, 0) == 10000LL);

    /* 5. Audio DMA pump timer WITH verified IPCC IRQ: 4..10ms safety watchdog (event-driven wake) */
    assert(bm_compute_pump_wait_100ns(384U, 192U, 4U, 4U, 1) == 40000LL);
    assert(bm_compute_pump_wait_100ns(960U, 192U, 2U, 2U, 1) == 50000LL);
    assert(bm_compute_pump_wait_100ns(1920U, 192U, 2U, 2U, 1) == 100000LL);
    assert(bm_compute_pump_wait_100ns(384U, 192U, 1U, 4U, 1) == 10000LL);

    /* 6. Zero-division safety */
    assert(bm_compute_pump_wait_100ns(0U, 0U, 4U, 4U, 0) == 30000LL);

    /* 7. UCSI notify counter increments on UC_UCSI_USBC_NOTIFY_IND */
    MockEnv m;
    memset(&m, 0, sizeof(m));
    BM_IO_OPS ops;
    init_ops(&ops, &m);
    BM_CLIENT cli;
    bm_client_init(&cli, &ops);
    assert(cli.ucsi_ind_count == 0U);
    uint8_t ind[20];
    memset(ind, 0, sizeof(ind));
    wr_le32(ind + 0, PMIC_GLINK_OWNER_USBC);
    wr_le32(ind + 4, PMIC_GLINK_NOTIFY);
    wr_le32(ind + 8, UC_UCSI_USBC_NOTIFY_IND);
    bm_reactor_on_packet(&cli, ind, sizeof(ind), 1000ULL);
    assert(cli.ucsi_ind_count == 1U);
    assert(cli.ucsi_ind_pending == 1);
}

static void test_partner_source_pdos(void) {
    for (int scenario = 0; scenario < 6; ++scenario) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        m.version = scenario == 1 || scenario == 3 || scenario == 5 ? 0x0200U : 0x0110U;
        m.buf_len = m.version == 0x0110U ? 48U : 528U;
        m.zero_features = scenario != 1 && scenario != 3;
        m.local_pd = 0x0300U;
        m.status_pd = 0x0200U;
        m.status_len = scenario == 1 ? 11U : 9U;
        m.cap_len = scenario == 3 ? 12U : 16U;
        m.reject_pdos = scenario == 2;
        m.bad_pdo_length = scenario == 3;
        m.pdo_count = 7U;
        m.pdos[0] = 0x1912cU;
        m.pdos[1] = (180U << 10) | 300U;
        m.pdos[2] = (240U << 10) | 300U;
        m.pdos[3] = (300U << 10) | 300U;
        m.pdos[4] = (400U << 10) | 450U;
        m.pdos[5] = 0xC0DC213CU;
        m.pdos[6] = 0xC1A42164U;
        m.rdo = (5U << 28) | (150U << 10) | 150U;
        m.fg_auth[0] = m.fg_auth[1] = 1U;
        m.usb_online = 1U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, scenario == 4, 1, UCSI_PARTNER_UFP, 0);
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(cli.ucsi_local_pd_version == (scenario == 3 ? 0U : 0x0300U));
        assert(cli.ucsi_status_pd_version == (scenario == 1 ? 0x0200U : 0U));
        assert(cli.ucsi_rdo == (scenario == 4 ? 0U : m.rdo));
        assert(m.get_pdos_count == (scenario < 2 ? 2 : scenario < 4 ? 1 : 0));
        assert(cli.ucsi_partner_pdo_count == (scenario < 2 ? 7U : 0U));
        if (scenario < 2) assert(!memcmp(cli.ucsi_partner_pdos, m.pdos, sizeof(m.pdos)));
        assert(cli.ucsi_pdos_unsupported == (scenario == 2));
        BM_PD_SAMPLE report;
        bm_pd_sample(&cli, 1234U, &report);
        assert(sizeof(report) == 96U && report.interrupt_time == 1234U && report.ready);
        assert(report.count == cli.ucsi_partner_pdo_count && report.rdo == cli.ucsi_rdo);
        assert(report.local_pd == cli.ucsi_local_pd_version && report.status_pd == cli.ucsi_status_pd_version);
        assert(report.pdos[4] == (scenario < 2 ? m.pdos[4] : 0U));
        assert(cli.ucsi_step == UCSI_STEP_READY && !m.awaiting_ack);
        /* The dock can stay plugged in while the charger changes. */
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, UCSI_CONSTAT_CHANGE_PDOS);
        m.pdo_count = 1U;
        m.rdo = 1U << 28;
        m.pending_conn_change = 1;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(cli.ucsi_partner_pdo_count == ((scenario < 2 || scenario == 4) ? 1U : 0U));
        assert(cli.ucsi_partner_pdos[4] == 0U);
        if (scenario == 2) assert(m.get_pdos_count == 1);
        m.conn_status = UCSI_CONSTAT_CHANGE_CONNECT;
        m.pending_conn_change = 1;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(!cli.ucsi_partner_pdo_count && !cli.ucsi_partner_pdos[0] && !cli.ucsi_rdo);
        assert(!cli.ucsi_status_pd_version && !cli.ucsi_connected && !m.icl_write_count);
        bm_pd_sample(&cli, 5000U, &report);
        assert(!report.count && !report.rdo && !report.online && !report.pdos[0] && !report.mv);
        assert(!m.strict_ack_violation && !m.buf_len_violation && !m.awaiting_ack);
    }
}

static void test_pd_recovery(void) {
    for (int i = 0; i < 8; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        BM_PD_SAMPLE_V2 report;
        m.display_off = 1;
        m.version = 0x0110U;
        m.zero_features = 1;
        m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
        m.usb_adap_type = m.real_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, 0);
        m.pdo_count = 7U;
        m.sink_count = 1;
        m.sink_pdos[0] = 0x1912cU;
        for (unsigned j = 0; j < 7; ++j) m.pdos[j] = ((100U + j * 50U) << 10) | 300U;
        if (i == 0 || i == 5) m.pdo_errors[0] = m.pdo_errors[1] = 1;
        if (i == 1) m.pdo_errors[1] = 3;
        m.fail_page2_ack = i == 2;
        m.drop_page2_ack_resp = i == 3;
        m.busy_pdo_once = i == 4;
        m.drop_source_write_resp = i == 6;
        if (i == 7) m.pdos[5] = 0U; /* Invalid second page must not leak PDO5. */
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        if (i == 2 || i == 3) {
            bm_pd_sample_v2(&cli, 100U, &report);
            assert(!report.source_complete && report.v1.count == 4U && !report.v1.pdos[4]);
        }
        if (i == 5) {
            assert(cli.ucsi_pdo_query_failed == 3U);
            m.pending_conn_change = 1;
            m.conn_status = UCSI_CONSTAT_CHANGE_CONNECT;
            mock_push_ucsi_ind(&m);
            pump_reactor(&cli, &m, &snap, 50ULL, NULL);
            assert(!cli.ucsi_pdo_query_failed && !cli.ucsi_pdo_retries[0] && !cli.ucsi_pdo_retries[1]);
            m.pending_conn_change = 1;
            m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, UCSI_CONSTAT_CHANGE_CONNECT);
            mock_push_ucsi_ind(&m);
        }
        pump_reactor(&cli, &m, &snap, 3000ULL, NULL);
        bm_pd_sample_v2(&cli, m.now_ms, &report);
        assert(!m.awaiting_ack && !m.strict_ack_violation && !m.icl_write_count);
        assert(cli.ucsi_step == UCSI_STEP_READY && !cli.ucsi_pdo_query_failed);
        assert(m.get_pdos_count == ((i == 1 || i == 7) ? 2 : 3));
        assert(m.sink_reads == (i == 1 ? 4 : (i == 0 || i == 5) ? 2 : 1));
        assert(report.sink_state == BM_PDOS_COMPLETE && report.sink_count == 1U);
        assert(report.sink_pdos[0] == m.sink_pdos[0]);
        if (i == 7) {
            assert(!report.source_complete && report.v1.count == 4U && !report.v1.pdos[4]);
        } else {
            assert(report.source_complete && report.v1.count == 7U);
            assert(!memcmp(report.v1.pdos, m.pdos, sizeof(m.pdos)));
        }
        if (i == 0 || i == 1) {
            assert(m.pdo_sent_ms[1][1] - m.pdo_sent_ms[1][0] == 250ULL);
            if (i == 0) assert(m.pdo_sent_ms[0][1] - m.pdo_sent_ms[0][0] == 250ULL);
            if (i == 1) {
                assert(m.pdo_sent_ms[1][2] - m.pdo_sent_ms[1][1] == 500ULL);
                assert(m.pdo_sent_ms[1][3] - m.pdo_sent_ms[1][2] == 1000ULL);
            }
        }
    }
}

static void test_pd_sink_and_limits(void) {
    for (int i = 0; i < 11; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        BM_PD_SAMPLE_V2 report;
        m.version = 0x0110U;
        m.zero_features = 1;
        m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
        m.usb_adap_type = m.real_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, 0);
        m.rdo = 0x2302F0BCU;
        m.usb_max_ua = 1880000U;
        m.usb_ulim_ua = 1400000U;
        m.pdo_count = 4U;
        m.sink_count = 7;
        for (unsigned j = 0; j < 7; ++j) {
            m.pdos[j] = ((100U + j * 40U) << 10) | 188U;
            m.sink_pdos[j] = ((100U + j * 45U) << 10) | 300U;
        }
        m.reject_sink = i == 1;
        if (i == 2 || i == 3) m.bad_sink_page = i - 1;
        m.drop_sink = i == 4;
        m.fail_sink_send = i == 5;
        m.reject_source_page2 = i == 6;
        if (i == 7) m.sink_pdos[1] = 0U;
        if (i == 8) m.sink_count = 4;
        if (i == 9) m.sink_count = 0;
        m.drop_source = i == 10;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, (i == 4 || i == 10) ? 8000ULL : 2000ULL, NULL);
        bm_pd_sample_v2(&cli, 1234U, &report);
        assert(sizeof(report) == 152U && report.v1.interrupt_time == 1234U);
        assert(report.v1.rdo == m.rdo);
        if (m.drop_source) {
            assert(!report.v1.count && !report.source_complete && m.get_pdos_count == 4 && m.sink_reads == 2);
        } else {
            assert(report.v1.count == 4U && report.source_complete == (i != 6));
            /* A transport send failure is retried three times after the
             * initial attempt.  NOT_SUPPORTED and malformed pages remain
             * terminal and must not spin the state machine. */
            int expected_source_reads = 2;
            int expected_sink_reads = i == 4 || i == 5 ? 4 :
                ((i == 0 || i == 3 || i == 6 || i == 8) ? 2 : 1);
            assert(m.get_pdos_count == expected_source_reads && m.sink_reads == expected_sink_reads);
        }
        if (i == 0 || i == 6 || i == 8 || i == 10) {
            assert(report.sink_state == BM_PDOS_COMPLETE && report.sink_count == (uint32_t)m.sink_count);
            assert(!memcmp(report.sink_pdos, m.sink_pdos, report.sink_count * 4U));
        } else {
            assert(report.sink_state == (i == 1 ? BM_PDOS_UNSUPPORTED : BM_PDOS_FAILED));
            assert(!report.sink_count && !report.sink_pdos[0]);
        }
        assert(!cli.ucsi_pdo_query_failed);
        if (m.fail_sink_send) {
            for (int j = 0; j < 3; ++j)
                assert(m.pdo_sent_ms[1][j + 1] - m.pdo_sent_ms[1][j] == (250ULL << j));
        }
        assert(report.current_valid == 3U && report.current_max_ma == 1880 && report.input_limit_ma == 1400);
        assert(!m.strict_ack_violation && !m.awaiting_ack && !m.icl_write_count && cli.ucsi_step == UCSI_STEP_READY);
        m.usb_max_ua = 0xffffffffU;
        m.usb_curr_override_ua = m.usb_volt_override_uv = 0xffffffffU;
        m.usb_ulim_ua = 0U;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        bm_pd_sample_v2(&cli, 2345U, &report);
        assert(report.current_valid == 2U && !report.current_max_ma && !report.input_limit_ma);
        assert(!report.v1.mv && !report.v1.ma);
        m.pending_conn_change = 1;
        m.conn_status = i % 2 ? UCSI_CONSTAT_CHANGE_CONNECT :
            make_conn_status(UCSI_PWR_OPMODE_PD, 1, 1, 1, UCSI_PARTNER_UFP, 0);
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        bm_pd_sample_v2(&cli, 3456U, &report);
        assert(!report.sink_count && !report.source_complete && !report.current_valid && !report.v1.rdo);
        assert(report.sink_state == BM_PDOS_UNKNOWN && !report.sink_pdos[0] && !report.v1.count);
        if (i == 6) {
            /* A charger rejecting a continuation must not disable the next charger. */
            m.pending_conn_change = 1;
            m.reject_source_page2 = 0;
            m.pdo_count = 7U;
            m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, 0);
            mock_push_ucsi_ind(&m);
            pump_reactor(&cli, &m, &snap, 500ULL, NULL);
            bm_pd_sample_v2(&cli, 4000U, &report);
            assert(report.source_complete && report.v1.count == 7U && m.get_pdos_count == 4);
            assert(!m.awaiting_ack && !m.strict_ack_violation);
        }
    }
}

static void test_pd_contract_rechecks(void) {
    for (int i = 0; i < 8; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        BM_PD_SAMPLE_V3 report;
        int legacy = i >= 3;
        m.version = 0x0110U;
        m.zero_features = 1;
        m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
        m.usb_adap_type = m.real_type = m.usb_real_type = (i == 1 || i == 2) ? WINSHENG_USB_TYPE_PD : WINSHENG_USB_TYPE_SDP;
        m.usb_type = WINSHENG_USB_TYPE_SDP;
        m.conn_status = make_conn_status(legacy ? UCSI_PWR_OPMODE_DEFAULT : UCSI_PWR_OPMODE_PD,
                                         1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.pdo_count = 4U;
        m.pdos[0] = 0x0a01912cU;
        m.pdos[1] = 0x0002d12cU;
        m.pdos[2] = 0x0004b12cU;
        m.pdos[3] = 0x00064145U;
        m.rdo = 0x230320c8U;
        m.sink_count = 1;
        m.sink_pdos[0] = 0x2601912cU;
        m.usb_ulim_ua = 500000U;
        m.usb_volt_override_uv = i == 2 ? 8990000U : 4995000U;
        m.usb_volt_max_uv = 9000000U;
        m.usb_curr_override_ua = 450000U;
        m.usb_temp_raw = 310U;
        m.usb_compliant = 1U;
        if (i == 4) m.usb_real_type = WINSHENG_USB_TYPE_PD_PPS;
        if (i == 5) m.usb_moisture = 1U;
        if (i == 6) m.usb_volt_override_uv = 15000000U;
        if (i == 7) m.usb_real_type = UINT32_MAX;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 1000ULL, NULL);
        assert(!m.icl_write_count && !cli.pd_rechecks);
        if (i == 1) m.rdo = 0x130320c8U; /* New request without a notification. */
        if (i == 3) {
            m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_DFP, 0);
            m.usb_real_type = m.real_type = m.usb_adap_type = WINSHENG_USB_TYPE_PD;
            m.usb_volt_override_uv = 9000000U;
        }
        pump_reactor(&cli, &m, &snap, 35000ULL, NULL);
        bm_reactor_request_refresh(&cli, 1);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        bm_pd_sample_v3(&cli, m.now_ms, &report);
        assert(sizeof(report) == 184U && report.v2.v1.interrupt_time == m.now_ms);
        assert(report.rechecks == ((i == 0 || i == 4) ? 2U : (i == 1 || i == 3) ? 1U : 0U));
        assert(report.valid == (i == 7 ? 62U : 63U));
        assert(report.usb_real_type == (i == 7 ? 0U : m.usb_real_type));
        assert(report.voltage_max_mv == 9000U && report.usb_type == m.usb_type);
        assert(report.typec_compliant == 1U && report.usb_temp_raw == 310U && report.moisture_raw == m.usb_moisture);
        if (i <= 3) assert(report.v2.v1.rdo == m.rdo && report.v2.source_complete);
        assert(!m.icl_write_count && !m.strict_ack_violation && !m.awaiting_ack && !m.set_uor_count);
        assert(m.reset_count == 1 && !m.ack_ci_count);
        m.usb_temp_raw = m.usb_compliant = m.usb_volt_max_uv = m.usb_real_type = m.usb_moisture = UINT32_MAX;
        bm_reactor_request_refresh(&cli, 1);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        bm_pd_sample_v3(&cli, m.now_ms, &report);
        assert(report.valid == 4U && !report.usb_real_type && !report.voltage_max_mv && !report.usb_temp_raw);
        m.pending_conn_change = 1;
        m.conn_status = UCSI_CONSTAT_CHANGE_CONNECT;
        m.usb_online = 0U;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        bm_pd_sample_v3(&cli, m.now_ms, &report);
        assert(!report.valid && !report.rechecks && !report.v2.v1.rdo && !report.v2.v1.online);
    }
}

static void test_pd_power_role_reversal(void) {
    MockEnv m = {0};
    BM_CLIENT cli;
    BM_IO_OPS ops;
    WINSHENG_BATTMGR_SNAPSHOT snap = {0};
    m.version = 0x0110U;
    m.zero_features = 1;
    m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
    m.usb_adap_type = m.real_type = m.usb_real_type = WINSHENG_USB_TYPE_PD;
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 0, UCSI_PARTNER_DFP, 0);
    init_ops(&ops, &m);
    bm_client_init(&cli, &ops);
    bm_reactor_start(&cli, 0);
    pump_reactor(&cli, &m, &snap, 1000ULL, NULL);
    assert(cli.auth_state == AUTH_ST_CHECK_PDO2);
    /* The connector changes first. Battery manager still reports external PD. */
    m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 1, 0, UCSI_PARTNER_DFP, 0);
    m.pending_conn_change = 1;
    mock_push_ucsi_ind(&m);
    m.pdo2 = 0x00019096U;
    m.svid = XM_MIPPS_SVID;
    pump_reactor(&cli, &m, &snap, 15000ULL, NULL);
    assert(cli.ucsi_power_dir && cli.auth_state == AUTH_ST_IDLE);
    assert(!cli.ucsi_data_host_requested && !m.set_uor_count && !m.vdm_write_count);
    assert(!m.icl_write_count && !m.strict_ack_violation && !m.awaiting_ack);
}

static void test_interrupted_legacy_settle(void) {
    for (int i = 0; i < 4; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        m.version = 0x0110U;
        m.zero_features = 1;
        m.usb_online = m.fg_auth[0] = m.fg_auth[1] = 1U;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_DEFAULT, 1, 0, 1, UCSI_PARTNER_DFP, 0);
        m.real_type = m.usb_type = m.usb_adap_type = m.usb_real_type = WINSHENG_USB_TYPE_SDP;
        m.usb_ulim_ua = 500000U;
        m.icl_reflect_write = 1;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 1000ULL, NULL);
        assert(!m.icl_write_count && cli.icl_last_port_type == WINSHENG_USB_TYPE_SDP);
        if (i == 0) m.usb_type = WINSHENG_USB_TYPE_PD;
        if (i == 1) m.usb_volt_max_uv = 9000000U;
        if (i == 2) m.usb_real_type = 0x80U;
        if (i == 3) m.usb_moisture = 1U;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 3000ULL, NULL);
        assert(!m.icl_write_count && !cli.icl_last_port_type);
        m.usb_type = m.usb_real_type = WINSHENG_USB_TYPE_SDP;
        m.usb_volt_max_uv = 5000000U;
        m.usb_moisture = 0U;
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 1700ULL, NULL);
        assert(!m.icl_write_count);
        bm_reactor_request_refresh(&cli, 0);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        assert(m.icl_write_count == 1 && m.last_icl_written_ua == 900000U);
    }
}

static void test_pd_contract_changed_during_ack(void) {
    const uint32_t mv[] = { 5000U, 9000U, 15000U, 20000U };
    for (unsigned i = 0; i < 4; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        m.version = 0x0110U;
        m.zero_features = m.keep_conn_change_until_ack = 1;
        m.usb_online = m.fg_auth[0] = m.fg_auth[1] = 1U;
        m.usb_adap_type = m.real_type = m.usb_real_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, 1, UCSI_PARTNER_UFP, 0);
        m.rdo = i == 0 ? 0x230320c8U : 0x130320c8U;
        m.pdo_count = 4U;
        for (unsigned j = 0; j < 4; ++j) m.pdos[j] = ((mv[j] / 50U) << 10) | 300U;
        m.sink_count = 1;
        m.sink_pdos[0] = 0x2601912cU;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        uint32_t gen = cli.attach_gen;
        m.pending_conn_change = 1;
        m.conn_status |= UCSI_CONSTAT_CHANGE_POWER_LEVEL;
        m.rdo_on_ack = ((i + 1U) << 28) | 0x030320c8U;
        m.usb_volt_override_uv = mv[i] * 1000U;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 500ULL, NULL);
        assert(!m.rdo_on_ack && cli.ucsi_rdo == m.rdo && cli.ucsi_source_complete);
        assert(cli.ucsi_partner_pdos[i] == m.pdos[i] && cli.attach_gen == gen);
        assert(m.ack_ci_count == 1 && !m.awaiting_ack && !m.strict_ack_violation);
        assert(!m.icl_write_count && !m.set_uor_count && m.reset_count == 1);
    }
}

static void test_late_xiaomi_pdo2(void) {
    for (int i = 0; i < 6; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        m.version = 0x0110U;
        m.zero_features = 1;
        m.fg_auth[0] = m.fg_auth[1] = m.usb_online = 1U;
        m.usb_adap_type = m.real_type = m.usb_real_type = WINSHENG_USB_TYPE_PD;
        m.conn_status = make_conn_status(UCSI_PWR_OPMODE_PD, 1, 0, i == 1, UCSI_PARTNER_DFP, 0);
        m.svid = i == 2 ? 0x1234U : XM_MIPPS_SVID;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 5500ULL, NULL);
        assert(cli.late_pdo2_pending && !m.set_uor_count && !m.vdm_write_count);
        m.pdo2 = i == 3 ? UINT32_MAX : 0x00019096U;
        if (i == 4) m.usb_moisture = 1U;
        if (i == 5) m.usb_real_type = 0x80U;
        bm_reactor_request_refresh(&cli, 1);
        pump_reactor(&cli, &m, &snap, 20000ULL, NULL);
        assert(cli.late_pdo2_used == (i == 0) && m.set_uor_count == (i == 0));
        if (i) assert(!m.vdm_write_count);
        assert(!m.icl_write_count && !m.strict_ack_violation && !m.awaiting_ack);
        m.conn_status = UCSI_CONSTAT_CHANGE_CONNECT;
        m.pending_conn_change = 1;
        m.usb_online = 0U;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        assert(!cli.late_pdo2_pending && !cli.late_pdo2_used);
    }
}

static void setup_sheng_fixed_pd(MockEnv *m) {
    m->version = 0x0110U;
    m->local_pd = 0x0300U;
    m->zero_features = 1;
    m->fg_auth[0] = m->fg_auth[1] = m->usb_online = 1U;
    m->usb_adap_type = m->real_type = m->usb_real_type = WINSHENG_USB_TYPE_PD;
    m->usb_type = WINSHENG_USB_TYPE_SDP;
    m->conn_status = 0x200b0000U;
    m->pdo_count = 4;
    m->pdos[0] = 0x0a01912cU;
    m->pdos[1] = m->pdo2 = 0x0002d12cU;
    m->pdos[2] = 0x0004b12cU;
    m->pdos[3] = 0x00064145U;
    m->rdo = 0x230320c8U;
    m->sink_count = 1;
    m->sink_pdos[0] = 0x2601912cU;
    m->usb_ulim_ua = 1500000U;
    m->usb_volt_override_uv = 4938000U;
    m->usb_volt_max_uv = 5000000U;
    m->usb_curr_override_ua = 1397000U;
}

static void test_sheng_role_recovery(void) {
    for (int i = 0; i < 3; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        setup_sheng_fixed_pd(&m);
        m.pdos[3] = 0xc0dc213cU; /* PPS, SVID may require host role */
        m.reject_uor = i != 1;
        m.drop_uor = i == 1;
        m.fail_get_error = i == 2;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 45000ULL, NULL);
        assert(m.set_uor_count == 1 && cli.ucsi_data_host_error && !cli.ucsi_cmd_had_error);
        assert(m.error_reads == m.reject_uor && cli.pd_rechecks == 2U);
        assert(cli.ucsi_error_status == (i ? UINT32_MAX : 0x0200U));
        assert(!m.auto_power_count && !m.icl_write_count && !m.vdm_write_count);
        assert(!m.awaiting_ack && !m.strict_ack_violation && cli.ucsi_step == UCSI_STEP_READY);
    }
}

static void test_sheng_default_sink_power(void) {
    for (int i = 0; i < 13; ++i) {
        MockEnv m = {0};
        BM_CLIENT cli;
        BM_IO_OPS ops;
        WINSHENG_BATTMGR_SNAPSHOT snap = {0};
        BM_PD_SAMPLE_V4 report;
        setup_sheng_fixed_pd(&m);
        if (i == 2 || i == 3) m.reject_auto = i - 1;
        if (i == 4) m.drop_auto = 1;
        if (i == 5) m.conn_status |= 1U << 21;
        if (i == 6) m.usb_moisture = 1U;
        if (i == 7) m.usb_volt_override_uv = 9000000U;
        if (i == 8) m.pdos[0] |= 1U << 26;
        if (i == 9) m.conn_status |= 1U << 20;
        if (i == 10) m.usb_moisture = UINT32_MAX;
        if (i == 11) m.input_suspend = 1U;
        if (i == 12) m.rdo = 0x130320c8U;
        init_ops(&ops, &m);
        bm_client_init(&cli, &ops);
        bm_reactor_start(&cli, 0);
        pump_reactor(&cli, &m, &snap, 6000ULL, NULL);
        assert(!m.auto_power_count && !m.set_uor_count);
        pump_reactor(&cli, &m, &snap, 22000ULL, NULL);
        bm_pd_sample_v4(&cli, m.now_ms, &report);
        assert(sizeof(report) == 208U);
        assert(report.attempts == (i < 5) && m.auto_power_count == (i < 5));
        assert(!m.set_uor_count && !m.vdm_write_count && !m.icl_write_count);
        if (i < 5) {
            assert(report.charge_status == 0x3fU && report.target_mv == 9000U);
            assert(report.v3.rechecks == 2 && report.v3.v2.v1.mv == 4938U);
            if (i < 2) assert(report.recovery == BM_PD_ACKED);
            if (i == 2 || i == 3) assert(report.recovery == BM_PD_REJECTED && report.failed_cmd == 0x14U);
            assert(report.error_status == (i == 2 ? 0x0800U : UINT32_MAX));
        }
        if (i == 1) m.usb_volt_override_uv = 8975000U;
        pump_reactor(&cli, &m, &snap, 65000ULL, NULL);
        assert(m.auto_power_count == (i < 5) && !m.awaiting_ack && !m.strict_ack_violation);
        if (i == 0 || i == 4) assert(cli.pd_recovery == BM_PD_UNCONFIRMED);
        if (i == 1) assert(cli.pd_recovery == BM_PD_RECOVERED);
        assert(m.error_reads == (i == 2) && !cli.ucsi_cmd_had_error);
        m.conn_status = UCSI_CONSTAT_CHANGE_CONNECT;
        m.pending_conn_change = 1;
        m.usb_online = 0U;
        mock_push_ucsi_ind(&m);
        pump_reactor(&cli, &m, &snap, 100ULL, NULL);
        assert(!cli.pd_attempts && !cli.pd_target_mv && !cli.ucsi_last_failed_cmd);
        assert(cli.ucsi_charge_status == UINT32_MAX && cli.pd_recovery == BM_PD_IDLE);
    }
}

int main(void) {
    test_sheng_role_recovery();
    test_sheng_default_sink_power();
    test_pd_power_role_reversal();
    test_interrupted_legacy_settle();
    test_pd_contract_changed_during_ack();
    test_late_xiaomi_pdo2();
    test_pd_contract_rechecks();
    test_pd_recovery();
    test_pd_sink_and_limits();
    test_partner_source_pdos();
    test_ucsi_strict_654_and_no_pan_en();
    test_mipps_120w_full_ordering_and_concurrent_ucsi();
    test_pdo2_zero_and_non_xiaomi_svid_guards();
    test_disconnect_cancellation_and_replug();
    test_sdp_cdp_icl_stale_retention_and_kbd();
    test_sdp_cdp_icl_retry_during_pd_entry();
    test_dual_fg_and_vdm_crypto();
    test_pr174_ac_debounce_nonpd_watts_health_soh();
    test_pr174_smart_chg_bypass_state_machine();
    test_fg1_delay_no_zero_write_late_retry_and_ucsi_delay_latch();
    test_power_poll_caps_and_adaptive_pump_timer();
    printf("PASS: test_battmgr_ucsi_host (21 suites including PD discovery, recovery and ICL retry)\n");
    return 0;
}
