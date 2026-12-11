#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t uplink_pkts;
    uint32_t downlink_pkts;
    uint32_t arp_rewrites;
    uint32_t dhcp_bcast_fixes;
    uint32_t dropped_pkts;
} l2_bridge_stats_t;

/**
 * @brief Initialize the L2 MAC/ARP NAT bridge module and mapping table mutex.
 */
esp_err_t l2_bridge_nat_init(void);

/**
 * @brief Update the Wi-Fi STA MAC address used for L2 source masquerading.
 */
void l2_bridge_set_wifi_mac(const uint8_t mac[6]);

/**
 * @brief Clear all learned IP<->MAC mappings (e.g., when link goes down).
 */
void l2_bridge_flush_table(void);

/**
 * @brief Uplink handler (Ethernet -> Wi-Fi).
 *        Learns downstream IP<->MAC, sets DHCP broadcast flag, rewrites src MAC/ARP SHA,
 *        and transmits to Wi-Fi STA.
 */
void l2_bridge_handle_eth_rx(uint8_t *frame, uint16_t len);

/**
 * @brief Downlink handler (Wi-Fi -> Ethernet).
 *        Looks up target IP in NAT table, restores dst MAC/ARP THA,
 *        and transmits to Ethernet RJ45 port.
 */
void l2_bridge_handle_wifi_rx(uint8_t *frame, uint16_t len);

/**
 * @brief Retrieve bridge traffic statistics.
 */
void l2_bridge_get_stats(l2_bridge_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
