/**
  ******************************************************************************
  * @file    app_protocol_binary.c
  * @brief   测功机以太网高频二进制协议实现 (小端序, ARMCC V5 兼容)
  ******************************************************************************
  */

#include "app_protocol_binary.h"
#include "bsp_dac.h"
#include "bsp_io.h"
#include "bsp_cs1237.h"
#include "bsp_flash_cfg.h"
#include "bsp_jsy_mk1031.h"
#include "app_ota.h"
#include <math.h>
#include <string.h>

static uint16_t crc16_update(uint16_t crc, const uint8_t *buffer, uint32_t length)
{
    uint32_t i;
    uint8_t j;

    for (i = 0U; i < length; i++) {
        crc ^= (uint16_t)buffer[i];
        for (j = 0U; j < 8U; j++) {
            if (crc & 0x0001U) {
                crc = (crc >> 1) ^ 0xA001U;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

uint16_t proto_bin_calc_crc16(const uint8_t *buffer, uint32_t length)
{
    return crc16_update(0xFFFFU, buffer, length);
}

uint32_t proto_bin_pack_frame(uint8_t cmd_id, uint8_t seq, const void *payload, uint16_t payload_len, uint8_t *tx_buf, uint32_t max_len)
{
    uint32_t total_len = PROTO_BIN_FRAME_OVERHEAD + (uint32_t)payload_len;
    uint16_t crc;

    if (tx_buf == NULL || max_len < total_len) {
        return 0U;
    }

    tx_buf[0] = PROTO_BIN_HEADER_BYTE0;
    tx_buf[1] = PROTO_BIN_HEADER_BYTE1;
    tx_buf[2] = (uint8_t)(payload_len & 0xFFU);
    tx_buf[3] = (uint8_t)((payload_len >> 8) & 0xFFU);
    tx_buf[4] = cmd_id;
    tx_buf[5] = seq;

    if (payload_len > 0U && payload != NULL) {
        memcpy(&tx_buf[6], payload, payload_len);
    }

    crc = proto_bin_calc_crc16(tx_buf, 6U + (uint32_t)payload_len);
    tx_buf[6U + payload_len] = (uint8_t)(crc & 0xFFU);
    tx_buf[7U + payload_len] = (uint8_t)((crc >> 8) & 0xFFU);

    return total_len;
}

uint32_t proto_bin_pack_telemetry(uint8_t seq, const dyno_telemetry_snapshot_t *snap, uint8_t *tx_buf, uint32_t max_len)
{
    dyno_telemetry_snapshot_t pkt;
    if (snap == NULL) {
        return 0U;
    }
    memcpy(&pkt, snap, sizeof(dyno_telemetry_snapshot_t));
    /* [TEMP] Bit6=有效标志, Bit5:4=CS1237当前PGA档位 (0:1x, 1:2x, 2:64x, 3:128x) */
    pkt.io_status = (uint8_t)((pkt.io_status & 0x8FU) | 0x40U | (((uint8_t)cs1237_get_current_pga() & 0x03U) << 4));
    return proto_bin_pack_frame(CMD_DATA_REPORT, seq, &pkt, (uint16_t)sizeof(dyno_telemetry_snapshot_t), tx_buf, max_len);
}

uint32_t proto_bin_pack_register(uint8_t seq, uint8_t *tx_buf, uint32_t max_len)
{
    proto_register_payload_t reg;
    reg.station_id = bsp_io_get_station_id();
    bsp_io_get_mcu_uid(reg.mcu_uid);
    reg.fw_version = PROTO_BIN_FW_VERSION;
    return proto_bin_pack_frame(CMD_REGISTER, seq, &reg, (uint16_t)sizeof(reg), tx_buf, max_len);
}

uint32_t proto_bin_pack_ack(uint8_t seq, uint8_t reply_cmd, uint8_t reply_seq, uint8_t status_code, uint8_t *tx_buf, uint32_t max_len)
{
    proto_ack_payload_t ack;
    ack.reply_cmd_id = reply_cmd;
    ack.reply_seq    = reply_seq;
    ack.status_code  = status_code;
    return proto_bin_pack_frame(CMD_ACK, seq, &ack, (uint16_t)sizeof(ack), tx_buf, max_len);
}

void proto_bin_parser_init(proto_bin_parser_t *parser)
{
    if (parser != NULL) {
        memset(parser, 0, sizeof(proto_bin_parser_t));
    }
}

bool proto_bin_parse_byte(proto_bin_parser_t *p, uint8_t b)
{
    uint8_t hdr_buf[6];
    uint16_t calc_crc;

    if (p == NULL) {
        return false;
    }

    switch (p->state) {
        case 0: /* Header Byte 0: 0xAA */
            if (b == PROTO_BIN_HEADER_BYTE0) {
                p->state = 1U;
            }
            break;

        case 1: /* Header Byte 1: 0x55 */
            if (b == PROTO_BIN_HEADER_BYTE1) {
                p->state = 2U;
            } else if (b == PROTO_BIN_HEADER_BYTE0) {
                p->state = 1U;
            } else {
                p->state = 0U;
            }
            break;

        case 2: /* Length Low */
            p->rx_len = (uint16_t)b;
            p->state  = 3U;
            break;

        case 3: /* Length High */
            p->rx_len |= ((uint16_t)b << 8);
            if (p->rx_len > sizeof(p->payload_buf)) {
                p->state = 0U;
            } else {
                p->state = 4U;
            }
            break;

        case 4: /* CmdID */
            p->cmd_id = b;
            p->state  = 5U;
            break;

        case 5: /* Seq */
            p->seq    = b;
            p->rx_cnt = 0U;
            p->state  = (p->rx_len == 0U) ? 7U : 6U;
            break;

        case 6: /* Payload */
            p->payload_buf[p->rx_cnt++] = b;
            if (p->rx_cnt >= p->rx_len) {
                p->state = 7U;
            }
            break;

        case 7: /* CRC16 Low */
            p->rx_crc = (uint16_t)b;
            p->state  = 8U;
            break;

        case 8: /* CRC16 High */
            p->rx_crc |= ((uint16_t)b << 8);
            p->state = 0U;

            hdr_buf[0] = PROTO_BIN_HEADER_BYTE0;
            hdr_buf[1] = PROTO_BIN_HEADER_BYTE1;
            hdr_buf[2] = (uint8_t)(p->rx_len & 0xFFU);
            hdr_buf[3] = (uint8_t)((p->rx_len >> 8) & 0xFFU);
            hdr_buf[4] = p->cmd_id;
            hdr_buf[5] = p->seq;

            calc_crc = crc16_update(0xFFFFU, hdr_buf, 6U);
            if (p->rx_len > 0U) {
                calc_crc = crc16_update(calc_crc, p->payload_buf, p->rx_len);
            }
            if (calc_crc == p->rx_crc) {
                return true;
            }
            break;

        default:
            p->state = 0U;
            break;
    }

    return false;
}

void proto_bin_process_frame(uint8_t cmd_id, uint8_t seq, const uint8_t *payload, uint16_t len, uint8_t *ack_buf, uint32_t *ack_len)
{
    uint8_t status_code = PROTO_ACK_OK;
    dyno_ctrl_ctx_t ctx;
    bool need_ack = true;

    if (ack_len != NULL) {
        *ack_len = 0U;
    }

    /* 任何合法帧均刷新以太网心跳 */
    app_dyno_refresh_eth_hb();

    if (cmd_id == CMD_HEARTBEAT) {
        return; /* 心跳帧不回 ACK */
    }

    app_dyno_get_ctrl_ctx(&ctx);
    if (ctx.ctrl_source != CTRL_SRC_ETH && cmd_id != CMD_SYS_CTRL) {
        status_code = PROTO_ACK_ERR_CTRL_485;
        if (ack_buf != NULL && ack_len != NULL) {
            *ack_len = proto_bin_pack_ack(seq, cmd_id, seq, status_code, ack_buf, 64U);
        }
        return;
    }

    switch (cmd_id) {
        case CMD_SET_CONTROL:
            if (len == sizeof(proto_set_control_payload_t) && payload != NULL) {
                const proto_set_control_payload_t *p = (const proto_set_control_payload_t *)payload;
                if (ctx.fault_locked && p->work_mode != (uint8_t)DYNO_MODE_IDLE) {
                    status_code = PROTO_ACK_ERR_FAULT_LOCK;
                } else if (!app_dyno_set_control(CTRL_SRC_ETH, (dyno_mode_t)p->work_mode,
                                                 p->target_value, p->ramp_ms, p->min_speed_rpm)) {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_SET_IO:
            if (len == sizeof(proto_set_io_payload_t) && payload != NULL) {
                const proto_set_io_payload_t *p = (const proto_set_io_payload_t *)payload;
                if (!app_dyno_set_io(CTRL_SRC_ETH, p->io_mask)) {
                    status_code = PROTO_ACK_ERR_FAULT_LOCK;
                } else {
                    bsp_io_set_relays(p->io_mask);
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_SET_PID:
            if (len == sizeof(proto_set_pid_payload_t) && payload != NULL) {
                const proto_set_pid_payload_t *p = (const proto_set_pid_payload_t *)payload;
                if (!app_dyno_set_pid_config(p->loop_type, p->kp, p->ki, p->kd, p->out_min, p->out_max)) {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_SET_SAFETY:
            if (len == sizeof(proto_set_safety_payload_t) && payload != NULL) {
                const proto_set_safety_payload_t *p = (const proto_set_safety_payload_t *)payload;
                dyno_safety_cfg_t scfg;
                app_dyno_get_safety(&scfg);
                scfg.max_torque_nm = p->max_torque_nm;
                scfg.max_speed_rpm = p->max_speed_rpm;
                scfg.max_current_a = p->max_current_a;
                scfg.max_temp_c    = p->max_temp_c;
                scfg.max_dac_limit = p->max_dac_limit;
                scfg.hb_timeout_ms = p->hb_timeout_ms;
                if (!app_dyno_set_safety(&scfg)) {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_SYS_CTRL:
            if (len == sizeof(proto_sys_ctrl_payload_t) && payload != NULL) {
                const proto_sys_ctrl_payload_t *p = (const proto_sys_ctrl_payload_t *)payload;
                if (p->action == SYS_CTRL_ESTOP) {
                    app_dyno_emergency_stop();
                    bsp_io_set_relays(BSP_IO_RELAY_FAN);
                } else if (p->action == SYS_CTRL_CLEAR_FAULT) {
                    if (!bsp_io_is_estop_active()) {
                        app_dyno_clear_fault_latch();
                    } else {
                        status_code = PROTO_ACK_ERR_FAULT_LOCK;
                    }
                } else if (p->action == SYS_CTRL_TARE_TORQUE) {
                    dyno_persist_cfg_t cfg;
                    memcpy(&cfg, bsp_flash_cfg_get(), sizeof(dyno_persist_cfg_t));
                    cfg.torque_zero_mv = cs1237_get_stable_mv();
                    (void)bsp_flash_cfg_update(&cfg, true);
                } else if (p->action == SYS_CTRL_SET_ELEC_AC) {
                    if (!jsy_mk1031_request_elec_mode((uint8_t)ELEC_TYPE_AC)) {
                        status_code = PROTO_ACK_ERR_PARAM;
                    }
                } else if (p->action == SYS_CTRL_SET_ELEC_DC) {
                    if (!jsy_mk1031_request_elec_mode((uint8_t)ELEC_TYPE_DC)) {
                        status_code = PROTO_ACK_ERR_PARAM;
                    }
                } else if (p->action == SYS_CTRL_DEV_FORCE_50HZ_ON) {
                    app_dyno_set_dev_force_50hz(true);
                } else if (p->action == SYS_CTRL_DEV_FORCE_50HZ_OFF) {
                    app_dyno_set_dev_force_50hz(false);
                } else {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_CAL_TORQUE:
            if (len == sizeof(proto_cal_torque_payload_t) && payload != NULL) {
                proto_cal_torque_payload_t cal;
                dyno_persist_cfg_t cfg;
                memcpy(&cal, payload, sizeof(proto_cal_torque_payload_t));
                if ((cal.value != cal.value) || (fabsf(cal.value) > 1.0e9f)) {
                    status_code = PROTO_ACK_ERR_PARAM;
                } else if (cal.cal_mode == 0U) {
                    float curr_mv = cs1237_get_stable_mv();
                    float delta_mv;
                    memcpy(&cfg, bsp_flash_cfg_get(), sizeof(dyno_persist_cfg_t));
                    delta_mv = curr_mv - cfg.torque_zero_mv;
                    if ((fabsf(cal.value) < 1.0e-6f) || (fabsf(delta_mv) < 1.0e-6f)) {
                        status_code = PROTO_ACK_ERR_PARAM;
                    } else {
                        cfg.torque_gain = cal.value / delta_mv;
                        if (!bsp_flash_cfg_update(&cfg, true)) {
                            status_code = PROTO_ACK_ERR_PARAM;
                        }
                    }
                } else if (cal.cal_mode == 1U) {
                    if (fabsf(cal.value) < 1.0e-7f) {
                        status_code = PROTO_ACK_ERR_PARAM;
                    } else {
                        memcpy(&cfg, bsp_flash_cfg_get(), sizeof(dyno_persist_cfg_t));
                        cfg.torque_gain = cal.value;
                        if (!bsp_flash_cfg_update(&cfg, true)) {
                            status_code = PROTO_ACK_ERR_PARAM;
                        }
                    }
                } else {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_SET_DAC:
            if (len == sizeof(proto_set_dac_payload_t) && payload != NULL) {
                proto_set_dac_payload_t p;
                memcpy(&p, payload, sizeof(proto_set_dac_payload_t));
                if (p.channel > 1U || p.raw_value > 4095U) {
                    status_code = PROTO_ACK_ERR_PARAM;
                } else if (p.channel == 1U && ctx.fault_locked) {
                    status_code = PROTO_ACK_ERR_FAULT_LOCK;
                } else {
                    if (p.channel == 1U) {
                        app_dyno_set_test_dac_raw(p.raw_value);
                    }
                    bsp_dac_set_raw(p.channel, p.raw_value);
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_OTA_BEGIN:
            if (len == sizeof(proto_ota_begin_payload_t) && payload != NULL) {
                const proto_ota_begin_payload_t *p = (const proto_ota_begin_payload_t *)payload;
                if (!app_ota_begin(p->total_size, p->crc32)) {
                    status_code = app_dyno_is_active_mode() ? PROTO_ACK_ERR_FAULT_LOCK : PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_OTA_DATA:
            if (len > 4U && payload != NULL) {
                uint32_t offset;
                memcpy(&offset, payload, 4U);
                if (!app_ota_write_chunk(offset, &payload[4], (uint16_t)(len - 4U))) {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        case CMD_OTA_END:
            if (len == 0U) {
                if (!app_ota_end()) {
                    status_code = PROTO_ACK_ERR_PARAM;
                }
            } else {
                status_code = PROTO_ACK_ERR_PARAM;
            }
            break;

        default:
            status_code = PROTO_ACK_ERR_UNKNOWN_CMD;
            break;
    }

    if (need_ack && ack_buf != NULL && ack_len != NULL) {
        *ack_len = proto_bin_pack_ack(seq, cmd_id, seq, status_code, ack_buf, 64U);
    }
}
