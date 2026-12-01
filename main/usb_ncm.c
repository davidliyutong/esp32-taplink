#include "usb_ncm.h"
#include "esp_eth_com.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "router.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"
#include "tusb.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "usb_ncm";

typedef struct
{
    esp_netif_driver_base_t base;
    uint8_t netif_mac_addr[6];
    uint8_t usb_mac_addr[6];
} usb_ncm_driver_t;

static usb_ncm_driver_t s_driver;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_event_mutex;
static bool s_started;
static bool s_connected;
static bool s_suspended;
static bool s_restarting;
static uint32_t s_tx_inflight;
static volatile uint32_t s_rx_count;
static volatile uint32_t s_tx_count;

#define USB_NCM_TX_TIMEOUT_MS 20
#define USB_NCM_EVENT_POST_TIMEOUT_MS 100
#define USB_NCM_TX_DRAIN_MAX_MS 200

static void usb_ncm_start_dhcps_if_needed(void);
static void usb_ncm_post_start_once(void);
static void usb_ncm_post_connected_once(void);
static void usb_ncm_post_disconnected_once(void);

static void usb_ncm_make_local_mac(uint8_t out[6], const uint8_t base[6], uint8_t offset)
{
    memcpy(out, base, 6);

    uint16_t low = (uint16_t)out[5] + offset;
    out[5] = low & 0xFF;
    out[4] = (uint8_t)(out[4] + (low >> 8));

    out[0] |= 0x02;
    out[0] &= ~0x01;
}

static esp_err_t usb_ncm_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    portENTER_CRITICAL(&s_state_lock);
    bool can_tx = !s_restarting && s_connected && !s_suspended;
    if (can_tx) {
        s_tx_inflight++;
    }
    portEXIT_CRITICAL(&s_state_lock);

    if (!can_tx) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (tud_mounted()) {
        err = tinyusb_net_send_sync(buffer, len, NULL, pdMS_TO_TICKS(USB_NCM_TX_TIMEOUT_MS));
    }

    portENTER_CRITICAL(&s_state_lock);
    s_tx_inflight--;
    if (err == ESP_OK) {
        s_tx_count++;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return err;
}

static void usb_ncm_free_rx(void *h, void *buffer)
{
    (void)h;
    free(buffer);
}

static esp_err_t usb_ncm_recv_cb(void *buffer, uint16_t len, void *ctx)
{
    usb_ncm_driver_t *driver = (usb_ncm_driver_t *)ctx;
    portENTER_CRITICAL(&s_state_lock);
    bool restarting = s_restarting;
    portEXIT_CRITICAL(&s_state_lock);

    if (restarting || len == 0 || !driver->base.netif) {
        return ESP_OK;
    }

    void *buf_copy = malloc(len);
    if (!buf_copy) {
        ESP_LOGW(TAG, "rx drop: alloc failed (%u bytes)", len);
        return ESP_ERR_NO_MEM;
    }
    memcpy(buf_copy, buffer, len);
    s_rx_count++;
    esp_netif_receive(driver->base.netif, buf_copy, len, buf_copy);
    return ESP_OK;
}

uint32_t usb_ncm_get_rx_count(void)
{
    return s_rx_count;
}
uint32_t usb_ncm_get_tx_count(void)
{
    return s_tx_count;
}

void usb_ncm_prepare_restart(void)
{
    if (s_event_mutex) {
        xSemaphoreTake(s_event_mutex, portMAX_DELAY);
    }

    bool already_restarting = false;
    bool was_connected = false;
    portENTER_CRITICAL(&s_state_lock);
    if (s_restarting) {
        already_restarting = true;
    } else {
        s_restarting = true;
        s_suspended = false;
        was_connected = s_connected;
    }
    portEXIT_CRITICAL(&s_state_lock);

    if (already_restarting) {
        if (s_event_mutex) {
            xSemaphoreGive(s_event_mutex);
        }
        return;
    }

    ESP_LOGI(TAG, "Disconnecting USB NCM before restart");

    if (was_connected) {
        void *handle = &s_driver;
        esp_err_t post_err = esp_event_post(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &handle, sizeof(handle),
                                            pdMS_TO_TICKS(USB_NCM_EVENT_POST_TIMEOUT_MS));
        if (post_err == ESP_OK) {
            portENTER_CRITICAL(&s_state_lock);
            s_connected = false;
            portEXIT_CRITICAL(&s_state_lock);
        }
    }

    if (s_event_mutex) {
        xSemaphoreGive(s_event_mutex);
    }

    /* Wait for any in-flight tinyusb_net_send_sync() on tcpip_thread to exit before deinit. */
    for (int waited = 0; waited < USB_NCM_TX_DRAIN_MAX_MS; waited += 10) {
        portENTER_CRITICAL(&s_state_lock);
        uint32_t inflight = s_tx_inflight;
        portEXIT_CRITICAL(&s_state_lock);
        if (inflight == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (tud_inited()) {
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    tinyusb_net_deinit();
    esp_err_t err = tinyusb_driver_uninstall();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TinyUSB uninstall before restart failed: %s", esp_err_to_name(err));
    }
}

static void usb_ncm_port_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    void *handle = *(void **)event_data;
    if (handle != &s_driver)
        return;

    switch (event_id) {
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Port action: start");
        esp_netif_action_start(s_driver.base.netif, 0, 0, NULL);
        break;
    case ETHERNET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Port action: connected");
        esp_netif_action_connected(s_driver.base.netif, 0, 0, NULL);
        usb_ncm_start_dhcps_if_needed();
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "Port action: disconnected");
        esp_netif_action_disconnected(s_driver.base.netif, 0, 0, NULL);
        break;
    case ETHERNET_EVENT_STOP:
        esp_netif_action_stop(s_driver.base.netif, 0, 0, NULL);
        break;
    }
}

bool usb_ncm_is_connected(void)
{
    portENTER_CRITICAL(&s_state_lock);
    bool connected = s_connected && !s_suspended && !s_restarting;
    portEXIT_CRITICAL(&s_state_lock);
    return connected;
}

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!event) {
        return;
    }

    portENTER_CRITICAL(&s_state_lock);
    bool restarting = s_restarting;
    portEXIT_CRITICAL(&s_state_lock);
    if (restarting) {
        return;
    }

    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        portENTER_CRITICAL(&s_state_lock);
        s_suspended = false;
        portEXIT_CRITICAL(&s_state_lock);
        ESP_LOGI(TAG, "USB host attached");
        usb_ncm_post_start_once();
        usb_ncm_post_connected_once();
        break;
    case TINYUSB_EVENT_DETACHED:
        portENTER_CRITICAL(&s_state_lock);
        s_suspended = false;
        portEXIT_CRITICAL(&s_state_lock);
        ESP_LOGW(TAG, "USB host disconnected");
        usb_ncm_post_disconnected_once();
        break;
    case TINYUSB_EVENT_SUSPENDED:
        portENTER_CRITICAL(&s_state_lock);
        s_suspended = true;
        portEXIT_CRITICAL(&s_state_lock);
        ESP_LOGI(TAG, "USB host suspended (remote_wakeup=%d)", event->suspended.remote_wakeup);
        break;
    case TINYUSB_EVENT_RESUMED:
        portENTER_CRITICAL(&s_state_lock);
        s_suspended = false;
        portEXIT_CRITICAL(&s_state_lock);
        ESP_LOGI(TAG, "USB host resumed");
        if (tud_mounted()) {
            usb_ncm_post_start_once();
            usb_ncm_post_connected_once();
        }
        break;
    default:
        break;
    }
}

static void usb_ncm_post_start_once(void)
{
    if (s_event_mutex) {
        xSemaphoreTake(s_event_mutex, portMAX_DELAY);
    }

    portENTER_CRITICAL(&s_state_lock);
    bool should_post = !s_started && !s_restarting;
    portEXIT_CRITICAL(&s_state_lock);

    if (should_post) {
        void *handle = &s_driver;
        esp_err_t err = esp_event_post(ETH_EVENT, ETHERNET_EVENT_START, &handle, sizeof(handle), portMAX_DELAY);
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_state_lock);
            s_started = true;
            portEXIT_CRITICAL(&s_state_lock);
        } else {
            ESP_LOGE(TAG, "Failed to post ETH_EVENT start: %s", esp_err_to_name(err));
        }
    }

    if (s_event_mutex) {
        xSemaphoreGive(s_event_mutex);
    }
}

static void usb_ncm_post_connected_once(void)
{
    if (s_event_mutex) {
        xSemaphoreTake(s_event_mutex, portMAX_DELAY);
    }

    portENTER_CRITICAL(&s_state_lock);
    bool should_post = !s_connected && !s_restarting;
    portEXIT_CRITICAL(&s_state_lock);

    if (should_post) {
        void *handle = &s_driver;
        esp_err_t err = esp_event_post(ETH_EVENT, ETHERNET_EVENT_CONNECTED, &handle, sizeof(handle),
                                       pdMS_TO_TICKS(USB_NCM_EVENT_POST_TIMEOUT_MS));
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_state_lock);
            s_connected = true;
            portEXIT_CRITICAL(&s_state_lock);
        } else {
            ESP_LOGE(TAG, "Failed to post ETH_EVENT connected: %s", esp_err_to_name(err));
        }
    }

    if (s_event_mutex) {
        xSemaphoreGive(s_event_mutex);
    }
}

static void usb_ncm_post_disconnected_once(void)
{
    if (s_event_mutex) {
        xSemaphoreTake(s_event_mutex, portMAX_DELAY);
    }

    portENTER_CRITICAL(&s_state_lock);
    bool should_post = s_connected && !s_restarting;
    portEXIT_CRITICAL(&s_state_lock);

    if (should_post) {
        void *handle = &s_driver;
        esp_err_t err = esp_event_post(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &handle, sizeof(handle),
                                       pdMS_TO_TICKS(USB_NCM_EVENT_POST_TIMEOUT_MS));
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_state_lock);
            s_connected = false;
            portEXIT_CRITICAL(&s_state_lock);
        } else {
            ESP_LOGE(TAG, "Failed to post ETH_EVENT disconnected: %s", esp_err_to_name(err));
        }
    }

    if (s_event_mutex) {
        xSemaphoreGive(s_event_mutex);
    }
}

static void usb_ncm_init_cb(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_state_lock);
    s_suspended = false;
    portEXIT_CRITICAL(&s_state_lock);
    usb_ncm_post_start_once();
    usb_ncm_post_connected_once();
    ESP_LOGI(TAG, "USB NCM initialized by host");
}

static esp_err_t usb_ncm_post_attach(esp_netif_t *esp_netif, void *args)
{
    usb_ncm_driver_t *driver = (usb_ncm_driver_t *)args;
    driver->base.netif = esp_netif;

    const esp_netif_driver_ifconfig_t ifconfig = {
        .handle = driver,
        .transmit = usb_ncm_transmit,
        .driver_free_rx_buffer = usb_ncm_free_rx,
    };
    ESP_ERROR_CHECK(esp_netif_set_driver_config(esp_netif, &ifconfig));

    esp_netif_set_mac(esp_netif, driver->netif_mac_addr);
    return ESP_OK;
}

static void usb_ncm_start_dhcps_if_needed(void)
{
    esp_netif_dhcp_status_t status;
    esp_err_t err = esp_netif_dhcps_get_status(s_driver.base.netif, &status);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DHCP server status check failed: %s", esp_err_to_name(err));
        return;
    }

    if (status == ESP_NETIF_DHCP_INIT || status == ESP_NETIF_DHCP_STOPPED) {
        err = esp_netif_dhcps_start(s_driver.base.netif);
        if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGE(TAG, "DHCP server start failed: %s", esp_err_to_name(err));
        }
    }
}

esp_netif_t *usb_ncm_netif_create(const taplink_config_t *cfg)
{
    if (!s_event_mutex) {
        s_event_mutex = xSemaphoreCreateMutex();
        assert(s_event_mutex);
    }

    uint8_t base_mac[6];
    esp_efuse_mac_get_default(base_mac);
    usb_ncm_make_local_mac(s_driver.netif_mac_addr, base_mac, 4);
    usb_ncm_make_local_mac(s_driver.usb_mac_addr, base_mac, 5);

    esp_netif_ip_info_t ip_info;
    router_make_ip_info(cfg->usb_subnet, cfg->usb_prefix_len, cfg->dhcp_gw_enabled, &ip_info);

    esp_netif_inherent_config_t base_cfg = {
        .flags = ESP_NETIF_DHCP_SERVER,
        .mac = {0},
        .ip_info = &ip_info,
        .get_ip_event = 0,
        .lost_ip_event = 0,
        .if_key = "USB_NCM",
        .if_desc = "usb ncm",
        .route_prio = 50,
        .bridge_info = NULL,
    };

    esp_netif_config_t netif_cfg = {
        .base = &base_cfg,
        .driver = NULL,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };

    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    assert(netif);

    s_driver.base.post_attach = usb_ncm_post_attach;
    ESP_ERROR_CHECK(esp_netif_attach(netif, &s_driver));
    ESP_ERROR_CHECK(router_configure_dhcps(netif, cfg->usb_subnet, cfg->usb_prefix_len, cfg->dhcp_gw_enabled,
                                           cfg->dhcp_dns_enabled, "USB NCM"));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, usb_ncm_port_event_handler, NULL));

    ESP_LOGI(TAG,
             "USB NCM netif created, netif MAC=%02x:%02x:%02x:%02x:%02x:%02x usb "
             "MAC=%02x:%02x:%02x:%02x:%02x:%02x",
             s_driver.netif_mac_addr[0], s_driver.netif_mac_addr[1], s_driver.netif_mac_addr[2],
             s_driver.netif_mac_addr[3], s_driver.netif_mac_addr[4], s_driver.netif_mac_addr[5],
             s_driver.usb_mac_addr[0], s_driver.usb_mac_addr[1], s_driver.usb_mac_addr[2], s_driver.usb_mac_addr[3],
             s_driver.usb_mac_addr[4], s_driver.usb_mac_addr[5]);
    return netif;
}

esp_err_t usb_ncm_start(void)
{
    usb_ncm_post_start_once();

    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event_cb);
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = usb_ncm_recv_cb,
        .free_tx_buffer = NULL,
        .on_init_callback = usb_ncm_init_cb,
        .user_context = &s_driver,
    };
    memcpy(net_cfg.mac_addr, s_driver.usb_mac_addr, 6);
    ESP_ERROR_CHECK(tinyusb_net_init(&net_cfg));

    if (s_event_mutex) {
        xSemaphoreTake(s_event_mutex, portMAX_DELAY);
        bool should_post = false;
        portENTER_CRITICAL(&s_state_lock);
        should_post = !s_connected && !s_restarting && tud_mounted();
        portEXIT_CRITICAL(&s_state_lock);
        if (should_post) {
            void *handle = &s_driver;
            esp_err_t err = esp_event_post(ETH_EVENT, ETHERNET_EVENT_CONNECTED, &handle, sizeof(handle),
                                           pdMS_TO_TICKS(USB_NCM_EVENT_POST_TIMEOUT_MS));
            if (err == ESP_OK) {
                portENTER_CRITICAL(&s_state_lock);
                s_connected = true;
                portEXIT_CRITICAL(&s_state_lock);
            }
        }
        xSemaphoreGive(s_event_mutex);
    }

    ESP_LOGI(TAG, "USB NCM started");
    return ESP_OK;
}
