/*!
    \file    mdns_app.c
    \brief   Lightweight mDNS (RFC 6762) / DNS-SD (RFC 6763) Querier & Responder for LwIP 1.3.1
*/

#include "mdns_app.h"
#include "lwip/udp.h"
#include "lwip/igmp.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "tcp_client_app.h"
#include "bsp_flash_cfg.h"
#include "systick.h"
#include <stdio.h>
#include <string.h>

#define MDNS_MCAST_IP0      224
#define MDNS_MCAST_IP1      0
#define MDNS_MCAST_IP2      0
#define MDNS_MCAST_IP3      251
#define MDNS_UDP_PORT       5353U

#define DNS_TYPE_A          1U
#define DNS_TYPE_PTR        12U
#define DNS_TYPE_SRV        33U
#define DNS_TYPE_ANY        255U

#define DNS_CLASS_IN        1U
#define DNS_CLASS_IN_FLUSH  0x8001U

#define MDNS_MAX_NAME_LEN   128U
#define MDNS_MAX_A_CACHE    4U

extern struct netif g_netif;

static struct udp_pcb *sg_mdns_pcb = NULL;
static struct ip_addr  sg_mdns_mcast_ip;
static uint32_t        sg_last_query_tick = 0U;
static uint32_t        sg_last_ip_addr = 0U;
static uint8_t         sg_fast_burst_cnt = 0U;
static bool            sg_host_discovered = false;
static bool            sg_igmp_joined = false;

typedef struct {
    char    name[MDNS_MAX_NAME_LEN];
    uint8_t ip[4];
} mdns_a_record_t;

static char mdns_tolower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static bool mdns_str_ieq(const char *a, const char *b)
{
    size_t i = 0U;
    if (a == NULL || b == NULL) {
        return false;
    }
    while (a[i] != '\0' && b[i] != '\0') {
        if (mdns_tolower(a[i]) != mdns_tolower(b[i])) {
            return false;
        }
        i++;
    }
    return (a[i] == '\0' && b[i] == '\0');
}

static uint16_t read_u16_be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void write_u16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void write_u32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

/*!
    \brief  Encode dotted domain name (e.g. "_dyno-host._tcp.local.") into DNS wire format
*/
static uint16_t dns_encode_name(const char *name, uint8_t *out, uint16_t max_len)
{
    uint16_t pos = 0U;
    const char *p = name;

    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        uint16_t seg_len;
        if (dot == NULL) {
            seg_len = (uint16_t)strlen(p);
        } else {
            seg_len = (uint16_t)(dot - p);
        }
        if (seg_len == 0U) {
            if (dot != NULL) {
                p = dot + 1;
                continue;
            }
            break;
        }
        if (seg_len > 63U || (uint16_t)(pos + 1U + seg_len + 1U) > max_len) {
            return 0U;
        }
        out[pos++] = (uint8_t)seg_len;
        memcpy(&out[pos], p, seg_len);
        pos += seg_len;
        p += seg_len;
        if (*p == '.') {
            p++;
        }
    }

    if (pos >= max_len) {
        return 0U;
    }
    out[pos++] = 0U;
    return pos;
}

/*!
    \brief  Decode DNS wire-format name with pointer compression (0xC0xx)
    \retval Next offset after name in packet, or 0 on malformed packet
*/
static uint16_t dns_decode_name(const uint8_t *pkt, uint16_t pkt_len, uint16_t offset,
                                char *out, uint16_t out_cap)
{
    uint16_t cur = offset;
    uint16_t out_pos = 0U;
    uint16_t next_offset = 0U;
    bool jumped = false;
    uint8_t jumps = 0U;

    if (out_cap == 0U) {
        return 0U;
    }
    out[0] = '\0';

    while (cur < pkt_len) {
        uint8_t len = pkt[cur];

        if (len == 0U) {
            if (!jumped) {
                next_offset = cur + 1U;
            }
            if (out_pos < out_cap) {
                if (out_pos > 0U && out_pos + 1U < out_cap) {
                    out[out_pos++] = '.';
                }
                out[out_pos] = '\0';
            } else {
                out[out_cap - 1U] = '\0';
            }
            return next_offset;
        }

        if ((len & 0xC0U) == 0xC0U) {
            uint16_t ptr;
            if ((uint16_t)(cur + 1U) >= pkt_len) {
                return 0U;
            }
            ptr = (uint16_t)(((uint16_t)(len & 0x3FU) << 8) | (uint16_t)pkt[cur + 1U]);
            if (ptr >= pkt_len || ++jumps > 16U) {
                return 0U;
            }
            if (!jumped) {
                next_offset = cur + 2U;
                jumped = true;
            }
            cur = ptr;
        } else if ((len & 0xC0U) == 0U) {
            uint16_t i;
            cur++;
            if ((uint16_t)(cur + len) > pkt_len) {
                return 0U;
            }
            if (out_pos > 0U && out_pos + 1U < out_cap) {
                out[out_pos++] = '.';
            }
            for (i = 0U; i < len; i++) {
                if (out_pos + 1U < out_cap) {
                    out[out_pos++] = (char)pkt[cur + i];
                }
            }
            cur += len;
        } else {
            return 0U;
        }
    }

    return 0U;
}

static void mdns_send_packet(const uint8_t *data, uint16_t len, struct ip_addr *dst_ip, u16_t dst_port)
{
    struct pbuf *p;

    if (sg_mdns_pcb == NULL || g_netif.ip_addr.addr == 0U) {
        return;
    }

    p = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
    if (p == NULL) {
        return;
    }

    memcpy(p->payload, data, len);
    udp_sendto(sg_mdns_pcb, p, dst_ip, dst_port);
    pbuf_free(p);
}

/*!
    \brief  Send mDNS PTR query for _dyno-host._tcp.local.
*/
static void mdns_send_host_query(void)
{
    uint8_t buf[128];
    uint16_t pos = 12U;
    uint16_t name_len;

    memset(buf, 0, sizeof(buf));
    /* Header: ID=0, Flags=0 (Standard Query), QDCOUNT=1 */
    write_u16_be(&buf[4], 1U);

    name_len = dns_encode_name(MDNS_HOST_SERVICE_TYPE, &buf[pos], (uint16_t)(sizeof(buf) - pos - 4U));
    if (name_len == 0U) {
        return;
    }
    pos += name_len;

    write_u16_be(&buf[pos], DNS_TYPE_PTR);
    pos += 2U;
    write_u16_be(&buf[pos], DNS_CLASS_IN);
    pos += 2U;

    mdns_send_packet(buf, pos, &sg_mdns_mcast_ip, MDNS_UDP_PORT);
}

/*!
    \brief  Send mDNS A-record response for dyno-node-<station_id>.local.
*/
static void mdns_send_node_a_response(struct ip_addr *dst_ip, u16_t dst_port)
{
    uint8_t buf[128];
    char node_name[64];
    uint16_t pos = 12U;
    uint16_t name_len;
    const dyno_persist_cfg_t *cfg = bsp_flash_cfg_get();

    if (g_netif.ip_addr.addr == 0U) {
        return;
    }

    snprintf(node_name, sizeof(node_name), "%s%u.local.", MDNS_NODE_HOST_PREFIX, (unsigned int)cfg->station_id);

    memset(buf, 0, sizeof(buf));
    /* Header: ID=0, Flags=0x8400 (Response + Authoritative), ANCOUNT=1 */
    write_u16_be(&buf[2], 0x8400U);
    write_u16_be(&buf[6], 1U);

    name_len = dns_encode_name(node_name, &buf[pos], (uint16_t)(sizeof(buf) - pos - 14U));
    if (name_len == 0U) {
        return;
    }
    pos += name_len;

    write_u16_be(&buf[pos], DNS_TYPE_A);
    pos += 2U;
    write_u16_be(&buf[pos], DNS_CLASS_IN_FLUSH);
    pos += 2U;
    write_u32_be(&buf[pos], 120U); /* TTL = 120s */
    pos += 4U;
    write_u16_be(&buf[pos], 4U);   /* RDLENGTH = 4 */
    pos += 2U;

    buf[pos++] = (uint8_t)(g_netif.ip_addr.addr);
    buf[pos++] = (uint8_t)(g_netif.ip_addr.addr >> 8);
    buf[pos++] = (uint8_t)(g_netif.ip_addr.addr >> 16);
    buf[pos++] = (uint8_t)(g_netif.ip_addr.addr >> 24);

    mdns_send_packet(buf, pos, dst_ip, dst_port);
}

static void mdns_handle_query(const uint8_t *pkt, uint16_t pkt_len, u16_t qdcount,
                              struct ip_addr *src_ip, u16_t src_port)
{
    uint16_t offset = 12U;
    u16_t i;
    char qname[MDNS_MAX_NAME_LEN];
    char node_name[64];
    const dyno_persist_cfg_t *cfg = bsp_flash_cfg_get();

    snprintf(node_name, sizeof(node_name), "%s%u.local.", MDNS_NODE_HOST_PREFIX, (unsigned int)cfg->station_id);

    for (i = 0U; i < qdcount; i++) {
        uint16_t qtype;
        uint16_t qclass;

        offset = dns_decode_name(pkt, pkt_len, offset, qname, sizeof(qname));
        if (offset == 0U || (uint16_t)(offset + 4U) > pkt_len) {
            return;
        }
        qtype = read_u16_be(&pkt[offset]);
        qclass = read_u16_be(&pkt[offset + 2U]);
        offset += 4U;

        if (mdns_str_ieq(qname, node_name) && (qtype == DNS_TYPE_A || qtype == DNS_TYPE_ANY)) {
            if ((qclass & 0x8000U) != 0U) {
                mdns_send_node_a_response(src_ip, src_port);
            } else {
                mdns_send_node_a_response(&sg_mdns_mcast_ip, MDNS_UDP_PORT);
            }
            return;
        }
    }
}

static void mdns_handle_response(const uint8_t *pkt, uint16_t pkt_len,
                                 u16_t qdcount, u16_t ancount, u16_t nscount, u16_t arcount)
{
    uint16_t offset = 12U;
    uint16_t i;
    uint16_t total_rrs = (uint16_t)(ancount + nscount + arcount);
    char rr_name[MDNS_MAX_NAME_LEN];
    char ptr_target[MDNS_MAX_NAME_LEN];
    char srv_target[MDNS_MAX_NAME_LEN];
    uint16_t srv_port = 0U;
    bool has_ptr = false;
    bool has_srv = false;
    mdns_a_record_t a_cache[MDNS_MAX_A_CACHE];
    uint8_t a_count = 0U;

    ptr_target[0] = '\0';
    srv_target[0] = '\0';

    /* Skip Question section if present */
    for (i = 0U; i < qdcount; i++) {
        offset = dns_decode_name(pkt, pkt_len, offset, rr_name, sizeof(rr_name));
        if (offset == 0U || (uint16_t)(offset + 4U) > pkt_len) {
            return;
        }
        offset += 4U;
    }

    /* Parse Answer + Authority + Additional RRs */
    for (i = 0U; i < total_rrs; i++) {
        uint16_t rtype;
        uint16_t rdlen;
        uint32_t ttl;
        uint16_t rdata_offset;

        offset = dns_decode_name(pkt, pkt_len, offset, rr_name, sizeof(rr_name));
        if (offset == 0U || (uint16_t)(offset + 10U) > pkt_len) {
            break;
        }

        rtype = read_u16_be(&pkt[offset]);
        /* skip rclass at offset + 2 */
        ttl = ((uint32_t)pkt[offset + 4U] << 24) |
              ((uint32_t)pkt[offset + 5U] << 16) |
              ((uint32_t)pkt[offset + 6U] << 8)  |
              ((uint32_t)pkt[offset + 7U]);
        rdlen = read_u16_be(&pkt[offset + 8U]);
        offset += 10U;

        if ((uint16_t)(offset + rdlen) > pkt_len) {
            break;
        }
        rdata_offset = offset;
        offset += rdlen;

        /* Ignore goodbye packets (TTL == 0) */
        if (ttl == 0U) {
            continue;
        }

        if (rtype == DNS_TYPE_PTR && mdns_str_ieq(rr_name, MDNS_HOST_SERVICE_TYPE)) {
            if (dns_decode_name(pkt, pkt_len, rdata_offset, ptr_target, sizeof(ptr_target)) != 0U) {
                has_ptr = true;
            }
        } else if (rtype == DNS_TYPE_SRV && rdlen >= 6U) {
            if ((has_ptr && mdns_str_ieq(rr_name, ptr_target)) ||
                strstr(rr_name, "_dyno-host._tcp.local") != NULL) {
                srv_port = read_u16_be(&pkt[rdata_offset + 4U]);
                if (dns_decode_name(pkt, pkt_len, (uint16_t)(rdata_offset + 6U),
                                    srv_target, sizeof(srv_target)) != 0U) {
                    has_srv = true;
                }
            }
        } else if (rtype == DNS_TYPE_A && rdlen == 4U) {
            if (a_count < MDNS_MAX_A_CACHE) {
                strncpy(a_cache[a_count].name, rr_name, MDNS_MAX_NAME_LEN - 1U);
                a_cache[a_count].name[MDNS_MAX_NAME_LEN - 1U] = '\0';
                memcpy(a_cache[a_count].ip, &pkt[rdata_offset], 4U);
                a_count++;
            }
        }
    }

    /* Do not switch server IP while an active TCP connection is already up */
    if (tcp_client_is_connected()) {
        return;
    }

    /* Match resolved SRV target (or MDNS_HOST_HOSTNAME) with A record */
    if (a_count > 0U) {
        const char *target_host = has_srv ? srv_target : MDNS_HOST_HOSTNAME;
        uint16_t target_port = (has_srv && srv_port > 0U) ? srv_port : TCP_CLIENT_DEFAULT_SERVER_PORT;

        for (i = 0U; i < a_count; i++) {
            if (mdns_str_ieq(a_cache[i].name, target_host)) {
                struct ip_addr cand_ip;
                IP4_ADDR(&cand_ip, a_cache[i].ip[0], a_cache[i].ip[1],
                         a_cache[i].ip[2], a_cache[i].ip[3]);

                /* Ignore addresses on a different subnet (e.g. PC virtual/other NICs) */
                if (g_netif.ip_addr.addr != 0U && g_netif.netmask.addr != 0U) {
                    if ((cand_ip.addr & g_netif.netmask.addr) !=
                        (g_netif.ip_addr.addr & g_netif.netmask.addr)) {
                        continue;
                    }
                }

                sg_host_discovered = true;
                tcp_client_set_server(a_cache[i].ip[0], a_cache[i].ip[1],
                                      a_cache[i].ip[2], a_cache[i].ip[3], target_port);
                break;
            }
        }
    }
}

static void mdns_udp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                          struct ip_addr *addr, u16_t port)
{
    uint8_t pkt_buf[512];
    uint16_t copy_len;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;

    (void)arg;
    (void)pcb;

    if (p == NULL) {
        return;
    }

    if (p->tot_len >= 12U) {
        copy_len = (p->tot_len > sizeof(pkt_buf)) ? (uint16_t)sizeof(pkt_buf) : p->tot_len;
        pbuf_copy_partial(p, pkt_buf, copy_len, 0U);

        flags   = read_u16_be(&pkt_buf[2]);
        qdcount = read_u16_be(&pkt_buf[4]);
        ancount = read_u16_be(&pkt_buf[6]);
        nscount = read_u16_be(&pkt_buf[8]);
        arcount = read_u16_be(&pkt_buf[10]);

        if ((flags & 0x8000U) == 0U) {
            /* Query packet */
            if (qdcount > 0U) {
                mdns_handle_query(pkt_buf, copy_len, qdcount, addr, port);
            }
        } else {
            /* Response / Announcement packet */
            if (ancount > 0U || arcount > 0U) {
                mdns_handle_response(pkt_buf, copy_len, qdcount, ancount, nscount, arcount);
            }
        }
    }

    pbuf_free(p);
}

void mdns_app_init(void)
{
    err_t err;

    IP4_ADDR(&sg_mdns_mcast_ip, MDNS_MCAST_IP0, MDNS_MCAST_IP1, MDNS_MCAST_IP2, MDNS_MCAST_IP3);

    sg_mdns_pcb = udp_new();
    if (sg_mdns_pcb == NULL) {
        printf("[mDNS] Error: Failed to allocate UDP PCB!\r\n");
        return;
    }

    err = udp_bind(sg_mdns_pcb, IP_ADDR_ANY, MDNS_UDP_PORT);
    if (err != ERR_OK) {
        printf("[mDNS] Error: udp_bind(5353) failed (err=%d)\r\n", err);
        udp_remove(sg_mdns_pcb);
        sg_mdns_pcb = NULL;
        return;
    }

    udp_recv(sg_mdns_pcb, mdns_udp_recv, NULL);
    sg_igmp_joined = false;
    sg_host_discovered = false;
    sg_last_ip_addr = 0U;
    sg_fast_burst_cnt = 0U;

    printf("[mDNS] Initialized (Service: %s)\r\n", MDNS_HOST_SERVICE_TYPE);
}

void mdns_app_trigger_query(void)
{
    sg_fast_burst_cnt = 0U;
    sg_last_query_tick = 0U;
}

bool mdns_app_has_discovered_host(void)
{
    return sg_host_discovered;
}

void mdns_app_poll(void)
{
    uint32_t now = sys_now();
    uint32_t interval;

    if (sg_mdns_pcb == NULL) {
        return;
    }

    /* Wait until interface has a valid IP and physical link is UP */
    if (g_netif.ip_addr.addr == 0U || !netif_is_link_up(&g_netif)) {
        sg_last_ip_addr = 0U;
        sg_igmp_joined = false;
        return;
    }

    /* Join IGMP 224.0.0.251 & announce local hostname whenever IP is newly acquired/changed */
    if (!sg_igmp_joined || sg_last_ip_addr != g_netif.ip_addr.addr) {
        sg_last_ip_addr = g_netif.ip_addr.addr;
        igmp_joingroup(&g_netif.ip_addr, &sg_mdns_mcast_ip);
        sg_igmp_joined = true;
        sg_fast_burst_cnt = 0U;
        sg_last_query_tick = now - MDNS_QUERY_INTERVAL_MS;
        mdns_send_node_a_response(&sg_mdns_mcast_ip, MDNS_UDP_PORT);
    }

    /* Periodically query for Host Computer while TCP client is not connected */
    if (!tcp_client_is_connected()) {
        interval = (sg_fast_burst_cnt < 3U) ? 500U : MDNS_QUERY_INTERVAL_MS;
        if ((now - sg_last_query_tick) >= interval) {
            sg_last_query_tick = now;
            if (sg_fast_burst_cnt < 3U) {
                sg_fast_burst_cnt++;
            }
            mdns_send_host_query();
        }
    }
}
