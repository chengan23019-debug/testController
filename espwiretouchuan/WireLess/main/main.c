#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <stdint.h>

#include "eth_driver.h"
#include "l2_bridge_nat.h"
#include "wifi_sta_remote.h"

static const char *TAG = "bridge_main";

/* 直接在代码中配置目标 Wi-Fi SSID 与密码（无需进入 menuconfig） */
#define BRIDGE_WIFI_SSID "Xiaomi_D649"
#define BRIDGE_WIFI_PASSWORD "64335270"

typedef enum {
  BRIDGE_STATE_INIT = 0,
  BRIDGE_STATE_WAIT_LINKS,
  BRIDGE_STATE_ACTIVE,
} bridge_state_t;

static volatile bool s_wifi_up = false;
static volatile bool s_eth_up = false;
static bridge_state_t s_state = BRIDGE_STATE_INIT;

static void update_bridge_state(void) {
  bridge_state_t prev = s_state;
  if (s_wifi_up && s_eth_up) {
    s_state = BRIDGE_STATE_ACTIVE;
  } else {
    s_state = BRIDGE_STATE_WAIT_LINKS;
  }

  if (s_state != prev) {
    if (s_state == BRIDGE_STATE_ACTIVE) {
      ESP_LOGI(TAG,
               ">>> L2 Transparent Bridge ACTIVE (Wi-Fi STA <-> Ethernet) <<<");
    } else {
      ESP_LOGW(TAG, ">>> L2 Bridge PAUSED (Wi-Fi=%s, Eth=%s) <<<",
               s_wifi_up ? "UP" : "DOWN", s_eth_up ? "UP" : "DOWN");
    }
  }
}

static void on_wifi_link_changed(bool connected, const uint8_t sta_mac[6]) {
  s_wifi_up = connected;
  if (connected) {
    l2_bridge_set_wifi_mac(sta_mac);
    ESP_LOGI(TAG, "Wi-Fi STA UP, masquerade MAC=" MACSTR, MAC2STR(sta_mac));
  } else {
    ESP_LOGW(TAG, "Wi-Fi STA DOWN");
  }
  update_bridge_state();
}

static void on_eth_link_changed(bool link_up) {
  s_eth_up = link_up;
  if (!link_up) {
    /* Flush learned IP<->MAC table when downstream cable is unplugged */
    l2_bridge_flush_table();
  }
  update_bridge_state();
}

void app_main(void) {
  ESP_LOGI(TAG, "Starting ESP32-P4 + ESP32-C6 L2 Wi-Fi-to-Ethernet Bridge");

  /* 1. Initialize NVS (required by Wi-Fi / esp_hosted) */
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  /* 2. Initialize network interface & default event loop */
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());

  /* 3. Initialize L2 MAC/ARP NAT engine */
  ESP_ERROR_CHECK(l2_bridge_nat_init());

  /* 4. Start Ethernet EMAC + PHY (promiscuous L2 mode) */
  ESP_ERROR_CHECK(eth_driver_init(on_eth_link_changed));

  /* 5. Start Remote Wi-Fi STA over SDIO (esp_wifi_remote + esp_hosted) */
  ESP_ERROR_CHECK(wifi_sta_remote_init(BRIDGE_WIFI_SSID, BRIDGE_WIFI_PASSWORD,
                                       on_wifi_link_changed));

  s_state = BRIDGE_STATE_WAIT_LINKS;
  update_bridge_state();

  /* 6. Periodic status & statistics monitor */
  l2_bridge_stats_t stats = {0};
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(10000));
    l2_bridge_get_stats(&stats);
    ESP_LOGI(TAG,
             "Status: State=%s | Wi-Fi=%s | Eth=%s | UL=%lu DL=%lu ARP=%lu "
             "DHCP_BCAST=%lu DROP=%lu",
             (s_state == BRIDGE_STATE_ACTIVE) ? "ACTIVE" : "WAIT",
             s_wifi_up ? "UP" : "DOWN", s_eth_up ? "UP" : "DOWN",
             (unsigned long)stats.uplink_pkts,
             (unsigned long)stats.downlink_pkts,
             (unsigned long)stats.arp_rewrites,
             (unsigned long)stats.dhcp_bcast_fixes,
             (unsigned long)stats.dropped_pkts);
  }
}
