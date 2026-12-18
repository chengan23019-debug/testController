#include "wifi_sta_remote.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_remote.h"
#include "esp_private/wifi.h"
#include "sdkconfig.h"

#include "l2_bridge_nat.h"

static const char *TAG = "wifi_sta_rmt";

static bool s_wifi_connected = false;
static uint8_t s_sta_mac[6] = {0};
static uint32_t s_retry_count = 0;
static wifi_sta_link_cb_t s_link_cb = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static char s_target_ssid[33] = {0};

/*
 * Note: esp_wifi_remote translates esp_wifi_* calls into RPC calls to the
 * ESP32-C6 coprocessor over SDIO via esp_hosted, while keeping the standard
 * esp_wifi API surface and internal L2 RX/TX hooks.
 */
static esp_err_t wifi_sta_l2_rx_cb(void *buffer, uint16_t len, void *eb)
{
    if (buffer != NULL && len > 0) {
        l2_bridge_handle_wifi_rx((uint8_t *)buffer, len);
    }
    if (eb != NULL) {
        esp_wifi_internal_free_rx_buffer(eb);
    }
    return ESP_OK;
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Attempting Wi-Fi STA reconnect...");
    esp_wifi_connect();
}

static void schedule_reconnect(void)
{
    uint32_t delay_ms = 1500; /* Give AP time to clear stale association state */
    if (s_retry_count >= CONFIG_BRIDGE_WIFI_MAX_RETRY) {
        delay_ms = 5000; /* Backoff after fast retries */
    } else {
        s_retry_count++;
    }

    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != WIFI_EVENT) {
        return;
    }

    switch (event_id) {
    case WIFI_EVENT_STA_START:
        ESP_LOGI(TAG, "Wi-Fi STA started, connecting to SSID: %s", s_target_ssid);
        esp_wifi_connect();
        break;

    case WIFI_EVENT_STA_CONNECTED: {
        wifi_event_sta_connected_t *evt = (wifi_event_sta_connected_t *)event_data;
        s_retry_count = 0;
        ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, s_sta_mac));
        s_wifi_connected = true;

        ESP_LOGI(TAG, "Connected to AP (ch=%d), STA MAC=" MACSTR,
                 evt->channel, MAC2STR(s_sta_mac));

        /* Register raw L2 RX callback directly; no esp_netif/LwIP DHCP on P4 */
        esp_err_t err = esp_wifi_internal_reg_rxcb(WIFI_IF_STA, wifi_sta_l2_rx_cb);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_internal_reg_rxcb failed: %s", esp_err_to_name(err));
        }

        if (s_link_cb != NULL) {
            s_link_cb(true, s_sta_mac);
        }
        break;
    }

    case WIFI_EVENT_STA_DISCONNECTED: {
        wifi_event_sta_disconnected_t *evt = (wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Disconnected from AP (reason=%d)", evt->reason);
        s_wifi_connected = false;
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, NULL);

        if (s_link_cb != NULL) {
            s_link_cb(false, s_sta_mac);
        }
        schedule_reconnect();
        break;
    }

    default:
        break;
    }
}

esp_err_t wifi_sta_remote_init(const char *ssid, const char *password, wifi_sta_link_cb_t link_cb)
{
    s_link_cb = link_cb;

    const char *use_ssid = (ssid != NULL) ? ssid : CONFIG_BRIDGE_WIFI_SSID;
    const char *use_pass = (password != NULL) ? password : CONFIG_BRIDGE_WIFI_PASSWORD;
    strlcpy(s_target_ssid, use_ssid, sizeof(s_target_ssid));

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, use_ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, use_pass, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = (use_pass[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    /*
     * Disable PMF by default for better compatibility with WPA2/WPA3 mixed routers
     * (e.g. Xiaomi routers). Set capable=true, required=true only for WPA3-only APs.
     */
    wifi_config.sta.pmf_cfg.capable = false;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Disable Wi-Fi modem sleep to prevent ASSOC_EXPIRE (reason=4) and reduce bridge latency */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    /* Cache initial STA MAC */
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, s_sta_mac));
    ESP_LOGI(TAG, "Remote Wi-Fi initialized, STA MAC=" MACSTR, MAC2STR(s_sta_mac));

    return ESP_OK;
}

esp_err_t wifi_sta_remote_tx(void *buf, uint16_t len)
{
    if (!s_wifi_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    if (buf == NULL || len < 14) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_wifi_internal_tx(WIFI_IF_STA, buf, len);
}

bool wifi_sta_remote_is_connected(void)
{
    return s_wifi_connected;
}

esp_err_t wifi_sta_remote_get_mac(uint8_t mac_out[6])
{
    if (mac_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(mac_out, s_sta_mac, 6);
    return ESP_OK;
}
