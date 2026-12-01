#include "wifi_ap.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "router.h"
#include <string.h>

static const char *TAG = "wifi_ap";

#define AP_RESTART_TASK_STACK 4096
#define AP_RESTART_TASK_PRIO 3
#define AP_RESTART_INITIAL_DELAY_MS 2000
#define AP_RESTART_MAX_DELAY_MS 30000

static volatile int s_sta_count = 0;
static bool s_ap_running = false;
static bool s_recovery_active = false;
static bool s_ota_confirmed = false;
static portMUX_TYPE s_ap_state_lock = portMUX_INITIALIZER_UNLOCKED;
static int8_t s_tx_power = 44;

static void confirm_ota_if_pending(void)
{
    if (s_ota_confirmed) {
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "OTA image confirmed valid after WiFi AP start");
            s_ota_confirmed = true;
        } else {
            ESP_LOGE(TAG, "Failed to confirm OTA image: %s", esp_err_to_name(err));
        }
    } else {
        s_ota_confirmed = true;
    }
}

static int8_t clamp_tx_power(int8_t tx_power)
{
    if (tx_power < 8)
        return 8;
    if (tx_power > 80)
        return 80;
    return tx_power;
}

static bool ap_is_running_locked_read(void)
{
    portENTER_CRITICAL(&s_ap_state_lock);
    bool running = s_ap_running;
    portEXIT_CRITICAL(&s_ap_state_lock);
    return running;
}

static void ap_restart_task(void *arg)
{
    (void)arg;
    uint32_t delay_ms = AP_RESTART_INITIAL_DELAY_MS;
    uint32_t attempt = 0;

    while (true) {
        bool should_exit = false;
        portENTER_CRITICAL(&s_ap_state_lock);
        if (s_ap_running) {
            s_recovery_active = false;
            should_exit = true;
        }
        portEXIT_CRITICAL(&s_ap_state_lock);
        if (should_exit) {
            vTaskDelete(NULL);
            return;
        }

        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        if (ap_is_running_locked_read()) {
            continue;
        }

        attempt++;
        ESP_LOGW(TAG, "Attempting AP restart (attempt #%lu)", (unsigned long)attempt);
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) {
            esp_wifi_set_max_tx_power(s_tx_power);
            /* Give WIFI_EVENT_AP_START a chance to arrive before retrying. */
            for (int i = 0; i < 20 && !ap_is_running_locked_read(); i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (ap_is_running_locked_read()) {
                continue;
            }
            ESP_LOGW(TAG, "AP start returned OK but WIFI_EVENT_AP_START not yet received");
        } else {
            ESP_LOGE(TAG, "AP restart failed: %s", esp_err_to_name(err));
        }

        if (delay_ms < AP_RESTART_MAX_DELAY_MS) {
            delay_ms *= 2;
            if (delay_ms > AP_RESTART_MAX_DELAY_MS) {
                delay_ms = AP_RESTART_MAX_DELAY_MS;
            }
        }
    }
}

static void wifi_ap_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;

    switch (event_id) {
    case WIFI_EVENT_AP_START:
        portENTER_CRITICAL(&s_ap_state_lock);
        s_ap_running = true;
        portEXIT_CRITICAL(&s_ap_state_lock);
        confirm_ota_if_pending();
        ESP_LOGI(TAG, "WiFi AP started");
        break;
    case WIFI_EVENT_AP_STOP: {
        bool need_spawn = false;
        portENTER_CRITICAL(&s_ap_state_lock);
        s_ap_running = false;
        s_sta_count = 0;
        if (!s_recovery_active) {
            s_recovery_active = true;
            need_spawn = true;
        }
        portEXIT_CRITICAL(&s_ap_state_lock);

        ESP_LOGW(TAG, "WiFi AP stopped unexpectedly");
        if (need_spawn) {
            if (xTaskCreate(ap_restart_task, "ap_rst", AP_RESTART_TASK_STACK, NULL, AP_RESTART_TASK_PRIO, NULL) !=
                pdPASS) {
                portENTER_CRITICAL(&s_ap_state_lock);
                s_recovery_active = false;
                portEXIT_CRITICAL(&s_ap_state_lock);
                ESP_LOGE(TAG, "Failed to create AP recovery task");
            }
        }
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED: {
        wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *)event_data;
        s_sta_count++;
        ESP_LOGI(TAG, "Station " MACSTR " connected (aid=%d, total=%d)", MAC2STR(e->mac), e->aid, s_sta_count);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        wifi_event_ap_stadisconnected_t *e = (wifi_event_ap_stadisconnected_t *)event_data;
        if (s_sta_count > 0)
            s_sta_count--;
        ESP_LOGI(TAG, "Station " MACSTR " disconnected (reason=%d, total=%d)", MAC2STR(e->mac), e->reason, s_sta_count);
        break;
    }
    }
}

int wifi_ap_get_sta_count(void)
{
    return s_sta_count;
}

bool wifi_ap_is_started(void)
{
    return ap_is_running_locked_read();
}

esp_netif_t *wifi_ap_create(const taplink_config_t *cfg)
{
    esp_netif_inherent_config_t wifi_cfg = ESP_NETIF_INHERENT_DEFAULT_WIFI_AP();
    esp_netif_ip_info_t ip_info;
    router_make_ip_info(cfg->wifi_subnet, cfg->wifi_prefix_len, cfg->dhcp_gw_enabled, &ip_info);
    wifi_cfg.ip_info = &ip_info;

    esp_netif_t *netif = esp_netif_create_wifi(WIFI_IF_AP, &wifi_cfg);
    assert(netif);
    esp_wifi_set_default_wifi_ap_handlers();
    ESP_ERROR_CHECK(router_configure_dhcps(netif, cfg->wifi_subnet, cfg->wifi_prefix_len, cfg->dhcp_gw_enabled,
                                           cfg->dhcp_dns_enabled, "WiFi AP"));

    ESP_LOGI(TAG, "WiFi AP netif created (router mode)");
    return netif;
}

esp_err_t wifi_ap_start(const taplink_config_t *cfg)
{
    s_tx_power = clamp_tx_power(cfg->wifi_tx_power);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    uint8_t channel = cfg->wifi_channel;
    if (channel == 0 || channel > 13)
        channel = 1;

    wifi_config_t wifi_config = {
        .ap =
            {
                .channel = channel,
                .max_connection = 4,
                .authmode = WIFI_AUTH_WPA2_PSK,
                .pmf_cfg =
                    {
                        .capable = true,
                        .required = false,
                    },
            },
    };

    size_t ssid_len = strnlen(cfg->wifi_ssid, sizeof(wifi_config.ap.ssid));
    memcpy(wifi_config.ap.ssid, cfg->wifi_ssid, ssid_len);
    wifi_config.ap.ssid_len = ssid_len;

    size_t pass_len = strnlen(cfg->wifi_password, sizeof(wifi_config.ap.password) - 1);
    if (pass_len < 8) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
        wifi_config.ap.pmf_cfg.capable = false;
        wifi_config.ap.pmf_cfg.required = false;
        ESP_LOGW(TAG, "Password too short, using open auth");
    } else {
        memcpy(wifi_config.ap.password, cfg->wifi_password, pass_len);
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ap_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_wifi_set_max_tx_power(s_tx_power);

    ESP_LOGI(TAG, "WiFi AP started: SSID=%s ch=%d tx=%.1fdBm", cfg->wifi_ssid, channel, s_tx_power * 0.25f);
    return ESP_OK;
}
