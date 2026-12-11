#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback invoked when Ethernet RJ45 link state changes.
 *
 * @param link_up true if Ethernet link is up, false if link is down.
 */
typedef void (*eth_link_cb_t)(bool link_up);

/**
 * @brief Initialize ESP32-P4 internal EMAC + external RMII PHY in promiscuous L2 mode.
 *
 * @param link_cb Optional callback for Ethernet link up/down notifications.
 * @return ESP_OK on success.
 */
esp_err_t eth_driver_init(eth_link_cb_t link_cb);

/**
 * @brief Transmit a raw L2 Ethernet II frame out of the RJ45 port.
 *
 * @param buf Pointer to Ethernet II frame.
 * @param len Frame length in bytes.
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if Ethernet link is down.
 */
esp_err_t eth_driver_tx(const void *buf, uint32_t len);

/**
 * @brief Check whether the Ethernet RJ45 link is currently up.
 */
bool eth_driver_is_link_up(void);

#ifdef __cplusplus
}
#endif
