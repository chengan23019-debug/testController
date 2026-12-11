#include "eth_driver.h"

#include <stdlib.h>
#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_eth_phy.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "sdkconfig.h"

#include "l2_bridge_nat.h"

static const char *TAG = "eth_drv";

static esp_eth_handle_t s_eth_handle = NULL;
static bool s_eth_link_up = false;
static eth_link_cb_t s_link_cb = NULL;

/*
 * Raw L2 RX callback registered via esp_eth_update_input_path().
 * Ownership of `buffer` is transferred to this callback, so we must free() it.
 */
static esp_err_t eth_raw_input_cb(esp_eth_handle_t eth_handle, uint8_t *buffer,
                                  uint32_t length, void *priv)
{
    (void)eth_handle;
    (void)priv;

    if (buffer != NULL && length > 0) {
        l2_bridge_handle_eth_rx(buffer, (uint16_t)length);
    }
    free(buffer);
    return ESP_OK;
}

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != ETH_EVENT) {
        return;
    }

    uint8_t mac_addr[6] = {0};
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        s_eth_link_up = true;
        esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, mac_addr);
        ESP_LOGI(TAG, "Ethernet Link Up (EMAC MAC=" MACSTR ")", MAC2STR(mac_addr));
        if (s_link_cb != NULL) {
            s_link_cb(true);
        }
        break;

    case ETHERNET_EVENT_DISCONNECTED:
        s_eth_link_up = false;
        ESP_LOGW(TAG, "Ethernet Link Down");
        if (s_link_cb != NULL) {
            s_link_cb(false);
        }
        break;

    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet Started");
        break;

    case ETHERNET_EVENT_STOP:
        s_eth_link_up = false;
        ESP_LOGI(TAG, "Ethernet Stopped");
        break;

    default:
        break;
    }
}

esp_err_t eth_driver_init(eth_link_cb_t link_cb)
{
    s_link_cb = link_cb;

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t esp32_emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();

    /* SMI (MDIO/MDC) GPIO configuration */
    esp32_emac_config.smi_gpio.mdc_num = CONFIG_BRIDGE_ETH_MDC_GPIO;
    esp32_emac_config.smi_gpio.mdio_num = CONFIG_BRIDGE_ETH_MDIO_GPIO;

    /* RMII Data Interface & 50MHz REF_CLK configuration */
    esp32_emac_config.interface = EMAC_DATA_INTERFACE_RMII;
    esp32_emac_config.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    esp32_emac_config.clock_config.rmii.clock_gpio = CONFIG_BRIDGE_ETH_RMII_REF_CLK_GPIO;

    esp32_emac_config.emac_dataif_gpio.rmii.tx_en_num = CONFIG_BRIDGE_ETH_RMII_TX_EN_GPIO;
    esp32_emac_config.emac_dataif_gpio.rmii.txd0_num = CONFIG_BRIDGE_ETH_RMII_TXD0_GPIO;
    esp32_emac_config.emac_dataif_gpio.rmii.txd1_num = CONFIG_BRIDGE_ETH_RMII_TXD1_GPIO;
    esp32_emac_config.emac_dataif_gpio.rmii.crs_dv_num = CONFIG_BRIDGE_ETH_RMII_CRS_DV_GPIO;
    esp32_emac_config.emac_dataif_gpio.rmii.rxd0_num = CONFIG_BRIDGE_ETH_RMII_RXD0_GPIO;
    esp32_emac_config.emac_dataif_gpio.rmii.rxd1_num = CONFIG_BRIDGE_ETH_RMII_RXD1_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&esp32_emac_config, &mac_config);
    if (mac == NULL) {
        ESP_LOGE(TAG, "Failed to create ESP32-P4 EMAC instance");
        return ESP_FAIL;
    }

    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = CONFIG_BRIDGE_ETH_PHY_ADDR;
    phy_config.reset_gpio_num = CONFIG_BRIDGE_ETH_PHY_RST_GPIO;

    /*
     * PHY Selection:
     * Default is IP101GRI. To switch to LAN8720 or RTL8201, select it in
     * menuconfig (BRIDGE_ETH_PHY_MODEL) or replace esp_eth_phy_new_ip101() below.
     */
    esp_eth_phy_t *phy = NULL;
#if defined(CONFIG_BRIDGE_ETH_PHY_IP101)
    phy = esp_eth_phy_new_ip101(&phy_config);
#elif defined(CONFIG_BRIDGE_ETH_PHY_LAN8720)
    phy = esp_eth_phy_new_lan87xx(&phy_config);
#elif defined(CONFIG_BRIDGE_ETH_PHY_RTL8201)
    phy = esp_eth_phy_new_rtl8201(&phy_config);
#else
    phy = esp_eth_phy_new_ip101(&phy_config);
#endif
    if (phy == NULL) {
        ESP_LOGE(TAG, "Failed to create Ethernet PHY instance");
        return ESP_FAIL;
    }

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &s_eth_handle));

    /*
     * Enable Promiscuous Mode so EMAC forwards frames destined for any
     * downstream device MAC address (critical for L2 bridging).
     */
    bool promiscuous = true;
    ESP_ERROR_CHECK(esp_eth_ioctl(s_eth_handle, ETH_CMD_S_PROMISCUOUS, &promiscuous));

    /* Bypass LwIP/esp_netif and route all raw Ethernet frames directly to L2 bridge */
    ESP_ERROR_CHECK(esp_eth_update_input_path(s_eth_handle, eth_raw_input_cb, NULL));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_eth_start(s_eth_handle));
    ESP_LOGI(TAG, "Ethernet EMAC+PHY initialized in L2 promiscuous mode");

    return ESP_OK;
}

esp_err_t eth_driver_tx(const void *buf, uint32_t len)
{
    if (!s_eth_link_up || s_eth_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (buf == NULL || len < 14) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_eth_transmit(s_eth_handle, (void *)buf, len);
}

bool eth_driver_is_link_up(void)
{
    return s_eth_link_up;
}
