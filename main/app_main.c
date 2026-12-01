#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include <stdio.h>

#include "nvs_config.h"
#include "port_forward.h"
#include "router.h"
#include "usb_ncm.h"
#include "web_server.h"
#include "wifi_ap.h"

static const char *TAG = "main";

#define LED_GPIO GPIO_NUM_21
#define BUTTON_GPIO GPIO_NUM_0
#define RESET_HOLD_MS 5000
#define LED_BTN_POLL_MS 100
#define LED_BTN_TASK_STACK 3072
#define OTA_VERIFY_WAIT_MS 10000
#define PM_MIN_FREQ_MHZ 80

static taplink_config_t s_config;
static volatile bool s_booting = true;

static void configure_power_management(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = PM_MIN_FREQ_MHZ,
        .light_sleep_enable = false,
    };

    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
    ESP_LOGI(TAG, "Power management enabled: %d-%d MHz, light sleep off", PM_MIN_FREQ_MHZ,
             CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
#else
    ESP_LOGW(TAG, "Power management disabled; idle CPU stays at fixed clock");
#endif
}

static void led_button_task(void *arg)
{
    (void)arg;
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_direction(BUTTON_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BUTTON_GPIO, GPIO_PULLUP_ONLY);

    uint32_t btn_held_ms = 0;
    uint32_t blink_elapsed_ms = 0;
    int led_level = 1;
    gpio_set_level(LED_GPIO, led_level);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(LED_BTN_POLL_MS));

        uint32_t blink_ms = s_booting ? 100 : (usb_ncm_is_connected() ? 1000 : 500);
        blink_elapsed_ms += LED_BTN_POLL_MS;
        if (blink_elapsed_ms >= blink_ms) {
            blink_elapsed_ms = 0;
            led_level = !led_level;
            gpio_set_level(LED_GPIO, led_level);
        }

        if (gpio_get_level(BUTTON_GPIO) == 0) {
            btn_held_ms += LED_BTN_POLL_MS;
            if (btn_held_ms >= RESET_HOLD_MS) {
                ESP_LOGW(TAG, "Factory reset triggered by long press");
                gpio_set_level(LED_GPIO, 1);
                nvs_flash_erase();
                usb_ncm_prepare_restart();
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
        } else {
            btn_held_ms = 0;
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "esp32-taplink starting (version: %s)", FIRMWARE_VERSION);

    xTaskCreate(led_button_task, "led_btn", LED_BTN_TASK_STACK, NULL, 1, NULL);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(config_load(&s_config));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    configure_power_management();

    wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_cfg));

    esp_netif_t *usb_netif = usb_ncm_netif_create(&s_config);
    esp_netif_t *wifi_netif = wifi_ap_create(&s_config);
    ESP_ERROR_CHECK(router_start(usb_netif, wifi_netif, &s_config));

    ESP_ERROR_CHECK(web_server_start(&s_config));
    ESP_ERROR_CHECK(wifi_ap_start(&s_config));
    ESP_ERROR_CHECK(usb_ncm_start());
    ESP_ERROR_CHECK(port_forward_start(&s_config));

    s_booting = false;

    for (int waited = 0; waited < OTA_VERIFY_WAIT_MS && !wifi_ap_is_started(); waited += 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (wifi_ap_is_started()) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "All systems up. Router ready.");
    } else {
        ESP_LOGE(TAG, "WiFi AP did not start within %d ms", OTA_VERIFY_WAIT_MS);
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
        if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
            ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            if (!esp_ota_check_rollback_is_possible()) {
                ESP_LOGW(TAG, "No valid rollback image available; confirming current image to keep USB OTA recovery "
                              "enabled");
                esp_ota_mark_app_valid_cancel_rollback();
            } else {
                esp_err_t rb_err = esp_ota_mark_app_invalid_rollback();
                if (rb_err == ESP_OK) {
                    ESP_LOGE(TAG, "Pending OTA image marked invalid, rebooting into rollback partition");
                    usb_ncm_prepare_restart();
                    esp_restart();
                } else {
                    ESP_LOGE(TAG, "OTA rollback failed (%s); keeping USB management active", esp_err_to_name(rb_err));
                }
            }
        }
    }
}
