#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback invoked when Wi-Fi STA link state changes.
 *
 * @param connected true if associated with AP, false if disconnected.
 * @param sta_mac   6-byte Wi-Fi STA MAC address (valid when connected is true).
 */
typedef void (*wifi_sta_link_cb_t)(bool connected, const uint8_t sta_mac[6]);

/**
 * @brief Initialize remote Wi-Fi STA via esp_wifi_remote / esp-hosted (SDIO).
 *
 * @param ssid     Target Wi-Fi SSID (pass NULL to use CONFIG_BRIDGE_WIFI_SSID).
 * @param password Target Wi-Fi password (pass NULL to use CONFIG_BRIDGE_WIFI_PASSWORD).
 * @param link_cb  Optional callback for link up/down notifications.
 * @return ESP_OK on success.
 */
esp_err_t wifi_sta_remote_init(const char *ssid, const char *password, wifi_sta_link_cb_t link_cb);

/**
 * @brief Transmit a raw L2 Ethernet II frame over the remote Wi-Fi STA interface.
 *
 * @param buf Pointer to Ethernet II frame (14-byte header + payload).
 * @param len Frame length in bytes.
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if Wi-Fi is not connected.
 */
esp_err_t wifi_sta_remote_tx(void *buf, uint16_t len);

/**
 * @brief Check whether Wi-Fi STA is currently associated with the upstream AP.
 */
bool wifi_sta_remote_is_connected(void);

/**
 * @brief Get the cached 6-byte Wi-Fi STA MAC address.
 */
esp_err_t wifi_sta_remote_get_mac(uint8_t mac_out[6]);

#ifdef __cplusplus
}
#endif
