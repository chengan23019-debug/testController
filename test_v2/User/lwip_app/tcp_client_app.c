/*!
    \file    tcp_client_app.c
    \brief   测功机以太网高可靠 TCP 客户端实现 (支持自动重连、禁用Nagle、零拷贝DMA、突发大块回传)
*/

#include "tcp_client_app.h"
#include "lwip/memp.h"
#include "systick.h"
#include "app_dyno_global.h"
#include "app_protocol_binary.h"
#include "bsp_flash_cfg.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Global TCP Client State */
static struct tcp_pcb *g_client_pcb = NULL;
static tcp_client_state_t g_client_state = TCP_CLIENT_DISCONNECTED;
static uint32_t g_last_reconnect_tick = 0;
static uint32_t g_reconnect_backoff_ms = 1000U;
static uint32_t g_pcb_gen = 1U;
static uint32_t g_connect_start_tick = 0U;
static uint32_t g_last_rx_tick = 0U;
static uint32_t g_tx_stall_start_tick = 0U;
static uint32_t g_tx_drop_count = 0U;
static uint32_t g_disconnect_count = 0U;
static uint32_t g_last_tx_err_log_tick = 0U;

#define TCP_CLIENT_CONNECT_TIMEOUT_MS   5000U
#define TCP_CLIENT_TX_STALL_TIMEOUT_MS  5000U

static struct ip_addr g_server_ip;
static uint16_t g_server_port = TCP_CLIENT_DEFAULT_SERVER_PORT;

static proto_bin_parser_t g_bin_parser;
static uint8_t g_telemetry_seq = 0;
static volatile bool g_is_burst_transmitting = false;

/* Forward declarations */
static err_t app_tcp_client_connected(void *arg, struct tcp_pcb *tpcb, err_t err);
static err_t app_tcp_client_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
static void  app_tcp_client_error(void *arg, err_t err);
static err_t app_tcp_client_sent(void *arg, struct tcp_pcb *tpcb, u16_t len);

static void tcp_client_detach_callbacks(struct tcp_pcb *pcb)
{
    if (pcb != NULL) {
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_err(pcb, NULL);
        tcp_sent(pcb, NULL);
    }
}

static void tcp_client_abort_current(const char *reason, tcp_client_state_t next_state)
{
    uint32_t now = sys_now();
    uint16_t sndbuf = (g_client_pcb != NULL) ? tcp_sndbuf(g_client_pcb) : 0U;
    uint32_t rx_age = (g_last_rx_tick != 0U) ? (now - g_last_rx_tick) : 0U;

    g_disconnect_count++;
    printf("[TCP Client] Disconnect (%s) | state=%s sndbuf=%u rxAge=%ums txDrop=%u disc=%u\r\n",
           reason,
           tcp_client_get_state_str(),
           (unsigned int)sndbuf,
           (unsigned int)rx_age,
           (unsigned int)g_tx_drop_count,
           (unsigned int)g_disconnect_count);

    if (g_client_pcb != NULL) {
        struct tcp_pcb *pcb = g_client_pcb;
        g_client_pcb = NULL;
        tcp_client_detach_callbacks(pcb);
        tcp_abort(pcb);
    }
    g_pcb_gen++;
    g_tx_stall_start_tick = 0U;
    g_client_state = next_state;
    g_last_reconnect_tick = now;
}

/*!
    \brief      Initialize TCP Client Configuration
*/
void tcp_client_app_init(void)
{
    const dyno_persist_cfg_t *cfg = bsp_flash_cfg_get();

    IP4_ADDR(&g_server_ip,
             cfg->server_ip[0],
             cfg->server_ip[1],
             cfg->server_ip[2],
             cfg->server_ip[3]);
    g_server_port = cfg->server_port;

    g_client_state = TCP_CLIENT_DISCONNECTED;
    g_client_pcb = NULL;
    g_last_reconnect_tick = 0;
    g_reconnect_backoff_ms = 1000U;
    g_is_burst_transmitting = false;

    proto_bin_parser_init(&g_bin_parser);

    printf("[TCP Client] Initialized. Target Center Server: %d.%d.%d.%d:%d\r\n",
           (uint8_t)(g_server_ip.addr),
           (uint8_t)(g_server_ip.addr >> 8),
           (uint8_t)(g_server_ip.addr >> 16),
           (uint8_t)(g_server_ip.addr >> 24),
           g_server_port);
}

/*!
    \brief      Set Target Server IP and Port dynamically
*/
void tcp_client_set_server(uint8_t ip0, uint8_t ip1, uint8_t ip2, uint8_t ip3, uint16_t port)
{
    struct ip_addr new_ip;
    IP4_ADDR(&new_ip, ip0, ip1, ip2, ip3);

    /* Avoid tearing down an active or in-progress connection if target is unchanged */
    if (g_server_ip.addr == new_ip.addr && g_server_port == port &&
        (g_client_state == TCP_CLIENT_CONNECTED || g_client_state == TCP_CLIENT_CONNECTING)) {
        return;
    }

    g_server_ip = new_ip;
    g_server_port = port;
    printf("[TCP Client] Target server updated to %u.%u.%u.%u:%u\r\n",
           ip0, ip1, ip2, ip3, port);

    /* If currently connected or connecting, disconnect to reconnect to new server */
    if (g_client_pcb != NULL) {
        tcp_client_abort_current("server_changed", TCP_CLIENT_DISCONNECTED);
    } else {
        g_client_state = TCP_CLIENT_DISCONNECTED;
    }
    g_reconnect_backoff_ms = 1000U;
    g_last_reconnect_tick = sys_now() - g_reconnect_backoff_ms;
}

/*!
    \brief      TCP Connected Callback
*/
static err_t app_tcp_client_connected(void *arg, struct tcp_pcb *tpcb, err_t err)
{
    uint8_t reg_buf[64];
    uint32_t reg_len;
    uint32_t gen = (uint32_t)(uintptr_t)arg;

    if ((gen != g_pcb_gen) || (tpcb != g_client_pcb)) {
        printf("[TCP Client] Ignored stale connected cb (gen=%u cur=%u)\r\n",
               (unsigned int)gen, (unsigned int)g_pcb_gen);
        tcp_client_detach_callbacks(tpcb);
        tcp_abort(tpcb);
        return ERR_ABRT;
    }

    if (err == ERR_OK) {
        g_client_state = TCP_CLIENT_CONNECTED;
        g_reconnect_backoff_ms = 1000U;
        g_last_rx_tick = sys_now();
        g_tx_stall_start_tick = 0U;

        /* 核心优化 1: 立即彻底禁用 Nagle 算法，消除 40ms~200ms 的推流抖动 */
        tcp_nagle_disable(tpcb);

        /* 开启 TCP Keepalive (5s 空闲后每 1s 探测 3 次，快速感知半开断连) */
        tpcb->so_options |= SOF_KEEPALIVE;
#if LWIP_TCP_KEEPALIVE
        tpcb->keep_idle  = 5000U;
        tpcb->keep_intvl = 1000U;
        tpcb->keep_cnt   = 3U;
#endif

        /* 注册接收、错误及发送确认回调 */
        tcp_recv(tpcb, app_tcp_client_recv);
        tcp_err(tpcb, app_tcp_client_error);
        tcp_sent(tpcb, app_tcp_client_sent);

        proto_bin_parser_init(&g_bin_parser);
        app_dyno_refresh_eth_hb();

        /* 建连首帧立即发送 CMD_REGISTER (0x03) 注册包 */
        reg_len = proto_bin_pack_register(g_telemetry_seq++, reg_buf, sizeof(reg_buf));
        if (reg_len > 0U && tcp_sndbuf(tpcb) >= reg_len) {
            if (tcp_write(tpcb, reg_buf, (u16_t)reg_len, TCP_WRITE_FLAG_COPY) == ERR_OK) {
                tcp_output(tpcb);
            }
        }

        printf("[TCP Client] Connected to Center Server (%d.%d.%d.%d:%d) successfully! (Nagle Off, Keepalive On, gen=%u)\r\n",
               (uint8_t)(g_server_ip.addr),
               (uint8_t)(g_server_ip.addr >> 8),
               (uint8_t)(g_server_ip.addr >> 16),
               (uint8_t)(g_server_ip.addr >> 24),
               g_server_port,
               (unsigned int)gen);
    } else {
        printf("[TCP Client] Connection failed callback with err = %d\r\n", err);
        tcp_client_abort_current("connect_cb_err", TCP_CLIENT_RETRY_WAIT);
        return ERR_ABRT;
    }

    return ERR_OK;
}

/*!
    \brief      TCP Receive Callback
*/
static err_t app_tcp_client_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    uint8_t ack_buf[64];
    uint32_t ack_len = 0;
    uint8_t *payload_ptr;
    struct pbuf *q;
    u16_t i;
    uint32_t gen = (uint32_t)(uintptr_t)arg;

    if ((gen != g_pcb_gen) || (tpcb != g_client_pcb)) {
        if (p != NULL) {
            pbuf_free(p);
        }
        tcp_client_detach_callbacks(tpcb);
        tcp_close(tpcb);
        return ERR_OK;
    }

    if (p != NULL) {
        g_last_rx_tick = sys_now();
        tcp_recved(tpcb, p->tot_len);

        /* 逐 pbuf 链、逐字节传入二进制协议状态机解析 */
        for (q = p; q != NULL; q = q->next) {
            payload_ptr = (uint8_t *)q->payload;
            for (i = 0; i < q->len; i++) {
                if (proto_bin_parse_byte(&g_bin_parser, payload_ptr[i])) {
                    ack_len = sizeof(ack_buf);
                    proto_bin_process_frame(g_bin_parser.cmd_id, g_bin_parser.seq,
                                            g_bin_parser.payload_buf, g_bin_parser.rx_len,
                                            ack_buf, &ack_len);

                    if (ack_len > 0U && tcp_sndbuf(tpcb) >= ack_len) {
                        if (tcp_write(tpcb, ack_buf, (u16_t)ack_len, TCP_WRITE_FLAG_COPY) == ERR_OK) {
                            tcp_output(tpcb);
                        }
                    }
                }
            }
        }

        pbuf_free(p);
    } else if (err == ERR_OK) {
        /* Center server closed connection (FIN) - detach callbacks before tcp_close! */
        g_disconnect_count++;
        printf("[TCP Client] Center Server closed connection (FIN, gen=%u, disc=%u).\r\n",
               (unsigned int)gen, (unsigned int)g_disconnect_count);
        tcp_client_detach_callbacks(tpcb);
        g_client_pcb = NULL;
        g_pcb_gen++;
        g_tx_stall_start_tick = 0U;
        g_client_state = TCP_CLIENT_RETRY_WAIT;
        g_last_reconnect_tick = sys_now();
        return tcp_close(tpcb);
    }

    return ERR_OK;
}

/*!
    \brief      TCP Error Callback (PCB is already deallocated by LwIP before this callback)
*/
static void app_tcp_client_error(void *arg, err_t err)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    uint32_t rx_age = (g_last_rx_tick != 0U) ? (sys_now() - g_last_rx_tick) : 0U;

    if (gen != g_pcb_gen) {
        printf("[TCP Client] Ignored stale PCB error (err=%d, gen=%u != cur=%u)\r\n",
               err, (unsigned int)gen, (unsigned int)g_pcb_gen);
        return;
    }

    g_disconnect_count++;
    printf("[TCP Client] TCP Error occurred (err=%d, gen=%u, rxAge=%ums, txDrop=%u, disc=%u). Entering retry wait.\r\n",
           err,
           (unsigned int)gen,
           (unsigned int)rx_age,
           (unsigned int)g_tx_drop_count,
           (unsigned int)g_disconnect_count);
    g_client_pcb = NULL;
    g_pcb_gen++;
    g_tx_stall_start_tick = 0U;
    g_client_state = TCP_CLIENT_RETRY_WAIT;
    g_last_reconnect_tick = sys_now();
}

/*!
    \brief      TCP Sent Callback
*/
static err_t app_tcp_client_sent(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    (void)arg;
    (void)tpcb;
    (void)len;
    return ERR_OK;
}

extern struct netif g_netif;

/*!
    \brief      Periodic TCP Client State Machine Poll (Auto-Reconnect)
*/
void tcp_client_app_poll(void)
{
    uint32_t now = sys_now();
    err_t err;

    /* 前置核心门禁: 必须在成功获取到合法本地 IP (非 0.0.0.0) 且网线处于 Link UP 时才允许发起 TCP 连接 */
    if (g_netif.ip_addr.addr == 0 || !netif_is_link_up(&g_netif)) {
        if (g_client_state != TCP_CLIENT_DISCONNECTED) {
            tcp_client_abort_current((g_netif.ip_addr.addr == 0) ? "ip_lost" : "link_down",
                                     TCP_CLIENT_DISCONNECTED);
        }
        return;
    }

    switch (g_client_state) {
        case TCP_CLIENT_DISCONNECTED:
        case TCP_CLIENT_RETRY_WAIT:
            /* 指数退避自动重连中心服务器 (1s -> 2s -> 4s -> 8s) */
            if ((now - g_last_reconnect_tick) >= g_reconnect_backoff_ms) {
                g_last_reconnect_tick = now;
                if (g_reconnect_backoff_ms < 8000U) {
                    g_reconnect_backoff_ms <<= 1;
                    if (g_reconnect_backoff_ms > 8000U) {
                        g_reconnect_backoff_ms = 8000U;
                    }
                }

                if (g_client_pcb != NULL) {
                    tcp_client_detach_callbacks(g_client_pcb);
                    tcp_abort(g_client_pcb);
                    g_client_pcb = NULL;
                }

                g_client_pcb = tcp_new();
                if (g_client_pcb != NULL) {
                    g_pcb_gen++;
                    g_client_state = TCP_CLIENT_CONNECTING;
                    g_connect_start_tick = now;
                    tcp_arg(g_client_pcb, (void *)(uintptr_t)g_pcb_gen);
                    tcp_err(g_client_pcb, app_tcp_client_error);

                    /* 主动发起 TCP 握手 */
                    err = tcp_connect(g_client_pcb, &g_server_ip, g_server_port, app_tcp_client_connected);
                    if (err != ERR_OK) {
                        printf("[TCP Client] tcp_connect initiation returned err = %d\r\n", err);
                        tcp_client_detach_callbacks(g_client_pcb);
                        tcp_abort(g_client_pcb);
                        g_client_pcb = NULL;
                        g_client_state = TCP_CLIENT_RETRY_WAIT;
                    }
                } else {
                    printf("[TCP Client] Error: Cannot allocate new TCP PCB!\r\n");
                }
            }
            break;

        case TCP_CLIENT_CONNECTING:
            if ((now - g_connect_start_tick) >= TCP_CLIENT_CONNECT_TIMEOUT_MS) {
                tcp_client_abort_current("connect_timeout", TCP_CLIENT_RETRY_WAIT);
            }
            break;

        case TCP_CLIENT_CONNECTED:
            if ((g_client_pcb == NULL) || (g_client_pcb->state != ESTABLISHED)) {
                tcp_client_abort_current("pcb_not_established", TCP_CLIENT_RETRY_WAIT);
            } else if ((g_tx_stall_start_tick != 0U) &&
                       ((now - g_tx_stall_start_tick) >= TCP_CLIENT_TX_STALL_TIMEOUT_MS)) {
                tcp_client_abort_current("tx_stalled_5s", TCP_CLIENT_RETRY_WAIT);
            }
            break;

        default:
            g_client_state = TCP_CLIENT_DISCONNECTED;
            break;
    }
}

static uint32_t g_telemetry_sent_count = 0;

/*!
    \brief      发送 50Hz 遥测状态数据帧 (极低延迟、零抖动推流)
*/
void tcp_client_send_telemetry(void)
{
    dyno_telemetry_snapshot_t snap;
    uint8_t tx_buf[80];
    uint32_t tx_len;
    err_t err;

    if (g_client_state != TCP_CLIENT_CONNECTED || g_client_pcb == NULL) {
        return;
    }

    if (g_client_pcb->state != ESTABLISHED) {
        return;
    }

    app_dyno_get_snapshot(&snap);
    tx_len = proto_bin_pack_telemetry(g_telemetry_seq++, &snap, tx_buf, sizeof(tx_buf));

    if (tx_len > 0U) {
        u16_t avail = tcp_sndbuf(g_client_pcb);
        if (avail >= tx_len) {
            err = tcp_write(g_client_pcb, tx_buf, (u16_t)tx_len, TCP_WRITE_FLAG_COPY);
            if (err == ERR_OK) {
                /* 立即刷出，通知以太网 DMA 零延迟发送 */
                tcp_output(g_client_pcb);
                g_telemetry_sent_count++;
                g_tx_stall_start_tick = 0U;
            } else {
                uint32_t now = sys_now();
                g_tx_drop_count++;
                if (g_tx_stall_start_tick == 0U) {
                    g_tx_stall_start_tick = now;
                }
                if ((now - g_last_tx_err_log_tick) >= 1000U) {
                    g_last_tx_err_log_tick = now;
                    printf("[TCP Client] tcp_write failed (err=%d, sndbuf=%u, txDrop=%u)\r\n",
                           err, (unsigned int)avail, (unsigned int)g_tx_drop_count);
                }
            }
        } else {
            uint32_t now = sys_now();
            g_tx_drop_count++;
            if (g_tx_stall_start_tick == 0U) {
                g_tx_stall_start_tick = now;
            }
            if ((now - g_last_tx_err_log_tick) >= 1000U) {
                g_last_tx_err_log_tick = now;
                printf("[TCP Client] sndbuf full (avail=%u < %u, txDrop=%u)\r\n",
                       (unsigned int)avail, (unsigned int)tx_len, (unsigned int)g_tx_drop_count);
            }
        }
    }
}

/*!
    \brief      获取已发送的遥测数据包总数
*/
uint32_t tcp_client_get_sent_count(void)
{
    return g_telemetry_sent_count;
}

uint16_t tcp_client_get_sndbuf(void)
{
    if (g_client_state == TCP_CLIENT_CONNECTED && g_client_pcb != NULL) {
        return tcp_sndbuf(g_client_pcb);
    }
    return 0U;
}

uint32_t tcp_client_get_tx_drop_count(void)
{
    return g_tx_drop_count;
}

uint32_t tcp_client_get_last_rx_age_ms(void)
{
    if (g_client_state != TCP_CLIENT_CONNECTED || g_last_rx_tick == 0U) {
        return 0U;
    }
    return (sys_now() - g_last_rx_tick);
}

uint32_t tcp_client_get_disconnect_count(void)
{
    return g_disconnect_count;
}

/*!
    \brief      从 SDRAM 极速突发回传数据块 (大包非阻塞流控)
    \param[in]  chunk_data: 数据块指针 (例如 1024 字节)
    \param[in]  chunk_len: 数据块长度
    \param[in]  has_more_data: 是否还有后续数据块待发送
    \retval     true: 发送成功写入缓冲区, false: 缓冲区满需下一拍重试
*/
bool tcp_client_send_sdram_burst_chunk(const uint8_t *chunk_data, uint16_t chunk_len, bool has_more_data)
{
    u16_t available_buf;
    u8_t write_flags;
    err_t err;

    if (g_client_state != TCP_CLIENT_CONNECTED || g_client_pcb == NULL) {
        return false;
    }

    if (g_client_pcb->state != ESTABLISHED) {
        return false;
    }

    /* 1. 检查当前 TCP 发送缓冲区可用余量 */
    available_buf = tcp_sndbuf(g_client_pcb);

    if (available_buf >= chunk_len) {
        /* 2. 写入数据：如果有后续数据，打上 TCP_WRITE_FLAG_MORE 标志，允许网卡智能打包 */
        write_flags = TCP_WRITE_FLAG_COPY;
        if (has_more_data) {
            write_flags |= TCP_WRITE_FLAG_MORE;
        }

        err = tcp_write(g_client_pcb, chunk_data, chunk_len, write_flags);
        if (err == ERR_OK) {
            /* 3. 立即刷新输出，通知网卡 DMA 开始发送，零延迟发出 */
            tcp_output(g_client_pcb);
            return true;
        }
    }

    return false;
}

/*!
    \brief      Check if TCP Client is connected to Center Server
*/
bool tcp_client_is_connected(void)
{
    return (g_client_state == TCP_CLIENT_CONNECTED) && (g_client_pcb != NULL) && (g_client_pcb->state == ESTABLISHED);
}

/*!
    \brief      Get current client state
*/
tcp_client_state_t tcp_client_get_state(void)
{
    return g_client_state;
}

/*!
    \brief      Get client state description string
*/
const char *tcp_client_get_state_str(void)
{
    switch (g_client_state) {
        case TCP_CLIENT_DISCONNECTED: return "DISCONNECTED";
        case TCP_CLIENT_CONNECTING:   return "CONNECTING";
        case TCP_CLIENT_CONNECTED:    return "CONNECTED";
        case TCP_CLIENT_RETRY_WAIT:   return "RETRY_WAIT";
        default:                      return "UNKNOWN";
    }
}

/*!
    \brief      Set / Get burst transmission mode flag for adaptive FreeRTOS scheduling
*/
void tcp_client_set_burst_mode(bool is_bursting)
{
    g_is_burst_transmitting = is_bursting;
}

bool tcp_client_is_burst_mode(void)
{
    return g_is_burst_transmitting;
}
