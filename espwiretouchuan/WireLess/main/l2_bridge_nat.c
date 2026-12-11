#include "l2_bridge_nat.h"

#include <string.h>
#include "arpa/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_ip_addr.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "eth_driver.h"
#include "wifi_sta_remote.h"

static const char *TAG = "l2_nat";

#if CONFIG_BRIDGE_DEBUG_PKT_LOG
#define BRIDGE_DBG(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#else
#define BRIDGE_DBG(fmt, ...) do {} while (0)
#endif

#define ETH_TYPE_IPV4       0x0800
#define ETH_TYPE_ARP        0x0806
#define ETH_TYPE_IPV6       0x86DD

#define IP_PROTO_UDP        17
#define DHCP_SERVER_PORT    67
#define DHCP_CLIENT_PORT    68
#define DHCP_BCAST_FLAG     0x8000

#define ARP_OP_REQUEST      1
#define ARP_OP_REPLY        2

#define NAT_TTL_MS          ((uint32_t)CONFIG_BRIDGE_NAT_ENTRY_TTL_SEC * 1000U)

typedef struct __attribute__((packed)) {
    uint8_t  dst_mac[6];
    uint8_t  src_mac[6];
    uint16_t eth_type;
} eth_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t oper;
    uint8_t  sha[6];
    uint32_t spa;
    uint8_t  tha[6];
    uint32_t tpa;
} arp_ipv4_t;

typedef struct __attribute__((packed)) {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t check;
    uint32_t saddr;
    uint32_t daddr;
} ipv4_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} udp_hdr_t;

typedef struct __attribute__((packed)) {
    uint8_t  op;
    uint8_t  htype;
    uint8_t  hlen;
    uint8_t  hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint32_t ciaddr;
    uint32_t yiaddr;
    uint32_t siaddr;
    uint32_t giaddr;
    uint8_t  chaddr[16];
} dhcp_bootp_hdr_t;

typedef struct {
    bool     valid;
    uint32_t ip_addr;       /* Network byte order */
    uint8_t  real_mac[6];
    uint32_t last_seen_ms;
} l2_nat_entry_t;

static l2_nat_entry_t s_nat_table[CONFIG_BRIDGE_NAT_TABLE_SIZE];
static uint8_t s_wifi_sta_mac[6] = {0};
static bool s_wifi_mac_valid = false;
static SemaphoreHandle_t s_nat_mutex = NULL;
static l2_bridge_stats_t s_stats = {0};

static inline uint32_t get_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static inline bool is_mac_zero(const uint8_t mac[6])
{
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static inline bool is_mac_multicast_or_bcast(const uint8_t mac[6])
{
    return (mac[0] & 0x01) != 0;
}

/*
 * RFC 1624 incremental checksum update for a 16-bit aligned field in UDP payload.
 */
static void udp_csum_update_u16(udp_hdr_t *udp, uint16_t old_val, uint16_t new_val)
{
    if (udp->checksum == 0) {
        return; /* Checksum disabled in IPv4 UDP */
    }
    uint32_t sum = (uint16_t)~udp->checksum;
    sum += (uint16_t)~old_val;
    sum += new_val;
    sum = (sum & 0xFFFFU) + (sum >> 16);
    sum = (sum & 0xFFFFU) + (sum >> 16);
    uint16_t new_csum = (uint16_t)~sum;
    udp->checksum = (new_csum == 0) ? 0xFFFF : new_csum;
}

static void nat_table_learn(uint32_t ip_nbo, const uint8_t mac[6])
{
    if (ip_nbo == 0 || is_mac_zero(mac) || is_mac_multicast_or_bcast(mac)) {
        return;
    }

    uint32_t now = get_now_ms();
    int free_idx = -1;
    int oldest_idx = 0;
    uint32_t oldest_time = UINT32_MAX;

    xSemaphoreTake(s_nat_mutex, portMAX_DELAY);

    for (int i = 0; i < CONFIG_BRIDGE_NAT_TABLE_SIZE; i++) {
        if (s_nat_table[i].valid) {
            if ((now - s_nat_table[i].last_seen_ms) > NAT_TTL_MS) {
                s_nat_table[i].valid = false;
                if (free_idx < 0) {
                    free_idx = i;
                }
                continue;
            }
            if (s_nat_table[i].ip_addr == ip_nbo) {
                if (memcmp(s_nat_table[i].real_mac, mac, 6) != 0) {
                    memcpy(s_nat_table[i].real_mac, mac, 6);
                    BRIDGE_DBG("NAT update: IP=" IPSTR " -> MAC=" MACSTR,
                               IP2STR((const ip4_addr_t *)&ip_nbo), MAC2STR(mac));
                }
                s_nat_table[i].last_seen_ms = now;
                xSemaphoreGive(s_nat_mutex);
                return;
            }
            if (s_nat_table[i].last_seen_ms < oldest_time) {
                oldest_time = s_nat_table[i].last_seen_ms;
                oldest_idx = i;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    int target_idx = (free_idx >= 0) ? free_idx : oldest_idx;
    s_nat_table[target_idx].valid = true;
    s_nat_table[target_idx].ip_addr = ip_nbo;
    memcpy(s_nat_table[target_idx].real_mac, mac, 6);
    s_nat_table[target_idx].last_seen_ms = now;

    xSemaphoreGive(s_nat_mutex);

    ESP_LOGI(TAG, "NAT learned: IP=" IPSTR " <-> MAC=" MACSTR,
             IP2STR((const ip4_addr_t *)&ip_nbo), MAC2STR(mac));
}

static bool nat_table_lookup(uint32_t ip_nbo, uint8_t mac_out[6])
{
    if (ip_nbo == 0) {
        return false;
    }

    uint32_t now = get_now_ms();
    bool found = false;

    xSemaphoreTake(s_nat_mutex, portMAX_DELAY);
    for (int i = 0; i < CONFIG_BRIDGE_NAT_TABLE_SIZE; i++) {
        if (s_nat_table[i].valid) {
            if ((now - s_nat_table[i].last_seen_ms) > NAT_TTL_MS) {
                s_nat_table[i].valid = false;
                continue;
            }
            if (s_nat_table[i].ip_addr == ip_nbo) {
                memcpy(mac_out, s_nat_table[i].real_mac, 6);
                s_nat_table[i].last_seen_ms = now;
                found = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_nat_mutex);

    return found;
}

esp_err_t l2_bridge_nat_init(void)
{
    if (s_nat_mutex == NULL) {
        s_nat_mutex = xSemaphoreCreateMutex();
        if (s_nat_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(s_nat_table, 0, sizeof(s_nat_table));
    memset(&s_stats, 0, sizeof(s_stats));
    return ESP_OK;
}

void l2_bridge_set_wifi_mac(const uint8_t mac[6])
{
    if (mac == NULL) {
        return;
    }
    memcpy(s_wifi_sta_mac, mac, 6);
    s_wifi_mac_valid = !is_mac_zero(mac);
}

void l2_bridge_flush_table(void)
{
    if (s_nat_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_nat_mutex, portMAX_DELAY);
    memset(s_nat_table, 0, sizeof(s_nat_table));
    xSemaphoreGive(s_nat_mutex);
    ESP_LOGI(TAG, "NAT table flushed");
}

void l2_bridge_get_stats(l2_bridge_stats_t *out_stats)
{
    if (out_stats != NULL) {
        memcpy(out_stats, &s_stats, sizeof(l2_bridge_stats_t));
    }
}

/* ============================================================================
 * UPLINK: Ethernet -> Wi-Fi (Source MAC Masquerading + DHCP Broadcast Flag)
 * ============================================================================ */
void l2_bridge_handle_eth_rx(uint8_t *frame, uint16_t len)
{
    if (!s_wifi_mac_valid || !wifi_sta_remote_is_connected()) {
        s_stats.dropped_pkts++;
        return;
    }
    if (frame == NULL || len < sizeof(eth_hdr_t)) {
        s_stats.dropped_pkts++;
        return;
    }

    eth_hdr_t *eth = (eth_hdr_t *)frame;

    /* Loop & invalid source MAC guard */
    if (is_mac_zero(eth->src_mac) || is_mac_multicast_or_bcast(eth->src_mac) ||
        memcmp(eth->src_mac, s_wifi_sta_mac, 6) == 0) {
        return;
    }

    uint16_t eth_type = ntohs(eth->eth_type);

    if (eth_type == ETH_TYPE_ARP) {
        if (len < sizeof(eth_hdr_t) + sizeof(arp_ipv4_t)) {
            s_stats.dropped_pkts++;
            return;
        }
        arp_ipv4_t *arp = (arp_ipv4_t *)(frame + sizeof(eth_hdr_t));
        if (ntohs(arp->htype) == 1 && ntohs(arp->ptype) == ETH_TYPE_IPV4 &&
            arp->hlen == 6 && arp->plen == 4) {
            /* Learn client IP<->MAC (skip 0.0.0.0 ARP probes) */
            nat_table_learn(arp->spa, eth->src_mac);

            /* Rewrite both Ethernet src_mac and ARP Sender Hardware Address */
            memcpy(arp->sha, s_wifi_sta_mac, 6);
            s_stats.arp_rewrites++;
            BRIDGE_DBG("UL ARP op=%u SPA=" IPSTR " SHA->WiFiMAC",
                       ntohs(arp->oper), IP2STR((const ip4_addr_t *)&arp->spa));
        }
    } else if (eth_type == ETH_TYPE_IPV4) {
        if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t)) {
            s_stats.dropped_pkts++;
            return;
        }
        ipv4_hdr_t *iph = (ipv4_hdr_t *)(frame + sizeof(eth_hdr_t));
        uint16_t ip_hdr_len = (uint16_t)(iph->ver_ihl & 0x0F) * 4U;
        if (ip_hdr_len < sizeof(ipv4_hdr_t) || len < sizeof(eth_hdr_t) + ip_hdr_len) {
            s_stats.dropped_pkts++;
            return;
        }

        if (iph->saddr != 0) {
            nat_table_learn(iph->saddr, eth->src_mac);
        }

        /* Check for DHCP Client -> Server (UDP 68 -> 67) */
        if (iph->protocol == IP_PROTO_UDP &&
            len >= sizeof(eth_hdr_t) + ip_hdr_len + sizeof(udp_hdr_t) + sizeof(dhcp_bootp_hdr_t)) {
            udp_hdr_t *udp = (udp_hdr_t *)(frame + sizeof(eth_hdr_t) + ip_hdr_len);
            if (ntohs(udp->src_port) == DHCP_CLIENT_PORT &&
                ntohs(udp->dst_port) == DHCP_SERVER_PORT) {
                dhcp_bootp_hdr_t *dhcp = (dhcp_bootp_hdr_t *)((uint8_t *)udp + sizeof(udp_hdr_t));
                uint16_t old_flags = dhcp->flags;
                if ((old_flags & htons(DHCP_BCAST_FLAG)) == 0) {
                    uint16_t new_flags = old_flags | htons(DHCP_BCAST_FLAG);
                    dhcp->flags = new_flags;
                    udp_csum_update_u16(udp, old_flags, new_flags);
                    s_stats.dhcp_bcast_fixes++;
                    BRIDGE_DBG("UL DHCP Discover/Request: set Broadcast Flag (client=" MACSTR ")",
                               MAC2STR(eth->src_mac));
                }
            }
        }
    } else if (eth_type == ETH_TYPE_IPV6) {
        BRIDGE_DBG("UL IPv6 src=" MACSTR " -> WiFiMAC", MAC2STR(eth->src_mac));
    }

    /* Replace Ethernet source MAC with ESP32-C6 Wi-Fi STA MAC (3-address rule) */
    memcpy(eth->src_mac, s_wifi_sta_mac, 6);

    if (wifi_sta_remote_tx(frame, len) == ESP_OK) {
        s_stats.uplink_pkts++;
    } else {
        s_stats.dropped_pkts++;
    }
}

/* ============================================================================
 * DOWNLINK: Wi-Fi -> Ethernet (Destination MAC & ARP THA Restoration)
 * ============================================================================ */
void l2_bridge_handle_wifi_rx(uint8_t *frame, uint16_t len)
{
    if (!eth_driver_is_link_up()) {
        s_stats.dropped_pkts++;
        return;
    }
    if (frame == NULL || len < sizeof(eth_hdr_t)) {
        s_stats.dropped_pkts++;
        return;
    }

    eth_hdr_t *eth = (eth_hdr_t *)frame;
    uint16_t eth_type = ntohs(eth->eth_type);
    bool is_bcast_or_mcast = is_mac_multicast_or_bcast(eth->dst_mac);

    if (eth_type == ETH_TYPE_ARP) {
        if (len < sizeof(eth_hdr_t) + sizeof(arp_ipv4_t)) {
            s_stats.dropped_pkts++;
            return;
        }
        arp_ipv4_t *arp = (arp_ipv4_t *)(frame + sizeof(eth_hdr_t));
        if (ntohs(arp->htype) == 1 && ntohs(arp->ptype) == ETH_TYPE_IPV4 &&
            arp->hlen == 6 && arp->plen == 4) {
            uint8_t real_mac[6];
            if (nat_table_lookup(arp->tpa, real_mac)) {
                memcpy(arp->tha, real_mac, 6);
                if (!is_bcast_or_mcast) {
                    memcpy(eth->dst_mac, real_mac, 6);
                }
                s_stats.arp_rewrites++;
                BRIDGE_DBG("DL ARP op=%u TPA=" IPSTR " -> MAC=" MACSTR,
                           ntohs(arp->oper), IP2STR((const ip4_addr_t *)&arp->tpa),
                           MAC2STR(real_mac));
            } else if (!is_bcast_or_mcast) {
                /* Unicast ARP to Wi-Fi MAC for unknown local IP: drop */
                s_stats.dropped_pkts++;
                return;
            }
        }
    } else if (eth_type == ETH_TYPE_IPV4) {
        if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t)) {
            s_stats.dropped_pkts++;
            return;
        }
        ipv4_hdr_t *iph = (ipv4_hdr_t *)(frame + sizeof(eth_hdr_t));
        uint16_t ip_hdr_len = (uint16_t)(iph->ver_ihl & 0x0F) * 4U;
        if (ip_hdr_len < sizeof(ipv4_hdr_t) || len < sizeof(eth_hdr_t) + ip_hdr_len) {
            s_stats.dropped_pkts++;
            return;
        }

        /* Inspect DHCP Server -> Client (UDP 67 -> 68) to pre-learn yiaddr<->chaddr */
        if (iph->protocol == IP_PROTO_UDP &&
            len >= sizeof(eth_hdr_t) + ip_hdr_len + sizeof(udp_hdr_t) + sizeof(dhcp_bootp_hdr_t)) {
            udp_hdr_t *udp = (udp_hdr_t *)(frame + sizeof(eth_hdr_t) + ip_hdr_len);
            if (ntohs(udp->src_port) == DHCP_SERVER_PORT &&
                ntohs(udp->dst_port) == DHCP_CLIENT_PORT) {
                dhcp_bootp_hdr_t *dhcp = (dhcp_bootp_hdr_t *)((uint8_t *)udp + sizeof(udp_hdr_t));
                if (dhcp->op == 2 && dhcp->hlen == 6) {
                    if (dhcp->yiaddr != 0) {
                        nat_table_learn(dhcp->yiaddr, dhcp->chaddr);
                    }
                    if (!is_bcast_or_mcast) {
                        memcpy(eth->dst_mac, dhcp->chaddr, 6);
                    }
                    BRIDGE_DBG("DL DHCP Reply yiaddr=" IPSTR " chaddr=" MACSTR,
                               IP2STR((const ip4_addr_t *)&dhcp->yiaddr), MAC2STR(dhcp->chaddr));
                    goto forward_to_eth;
                }
            }
        }

        if (!is_bcast_or_mcast) {
            uint8_t real_mac[6];
            if (nat_table_lookup(iph->daddr, real_mac)) {
                memcpy(eth->dst_mac, real_mac, 6);
                BRIDGE_DBG("DL IPv4 dst=" IPSTR " -> MAC=" MACSTR,
                           IP2STR((const ip4_addr_t *)&iph->daddr), MAC2STR(real_mac));
            } else {
                s_stats.dropped_pkts++;
                return;
            }
        }
    } else if (eth_type == ETH_TYPE_IPV6) {
        if (!is_bcast_or_mcast) {
            /* Unicast IPv6 without NDP cache: drop unless broadcast/multicast */
            s_stats.dropped_pkts++;
            return;
        }
    } else if (!is_bcast_or_mcast) {
        s_stats.dropped_pkts++;
        return;
    }

forward_to_eth:
    if (eth_driver_tx(frame, len) == ESP_OK) {
        s_stats.downlink_pkts++;
    } else {
        s_stats.dropped_pkts++;
    }
}
