#include <stdatomic.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_coex_i154.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "config_store.h"
#include "pu_client.h"
#include "unit_log.h"
#include "zigbee_bridge.h"

/* ESP-IDF 5.4 exports this symbol but omits its prototype from esp_coex_i154.h. */
esp_err_t esp_coex_wifi_i154_enable(void);

enum {
    ENV_CHANGED = 1U << 0,
    TOPICS_CHANGED = 1U << 1,
};

typedef struct {
    TaskHandle_t task;
    pu_client_t *client;
    zigbee_bridge_t *bridge;
    station_transport_t transport;
} station_app_t;

static station_app_t app;
static atomic_bool wifi_has_ip;
static const char *TAG = "app";

static void handle_client_input(pu_client_t *client, const char *topic_key, const char *topic,
                                const uint8_t *payload, size_t length, void *context)
{
    station_app_t *station = context;
    zigbee_bridge_handle_mqtt(client, topic_key, topic, payload, length, station->bridge);
}

static void handle_client_config_reload(
    pu_client_t *client, bool env_changed, bool topics_changed, void *context)
{
    (void)client;
    station_app_t *station = context;
    uint32_t events = (env_changed ? ENV_CHANGED : 0) | (topics_changed ? TOPICS_CHANGED : 0);
    if (events != 0) {
        xTaskNotify(station->task, events, eSetBits);
    }
}

static void handle_wifi_ip(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    (void)base;
    (void)id;
    (void)data;
    atomic_store(&wifi_has_ip, true);
}

static void wait_for_wifi_ip(void)
{
    unit_log(PU_LOG_INFO, "Waiting for Wi-Fi before starting Zigbee");
    int64_t started_ms = esp_timer_get_time() / 1000;
    while (!atomic_load(&wifi_has_ip)) {
        if ((esp_timer_get_time() / 1000) - started_ms >= 90000) {
            unit_log(PU_LOG_WARNING, "Wi-Fi still down; starting Zigbee anyway");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    unit_log(PU_LOG_INFO, "Wi-Fi is up; starting Zigbee");
}

static esp_err_t init_xiao_onboard_antenna(void)
{
    ESP_RETURN_ON_ERROR(gpio_reset_pin(GPIO_NUM_3), TAG, "reset RF switch power pin");
    ESP_RETURN_ON_ERROR(
        gpio_set_direction(GPIO_NUM_3, GPIO_MODE_OUTPUT), TAG, "configure RF switch power pin");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_3, 0), TAG, "enable RF switch");
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_RETURN_ON_ERROR(gpio_reset_pin(GPIO_NUM_14), TAG, "reset antenna select pin");
    ESP_RETURN_ON_ERROR(
        gpio_set_direction(GPIO_NUM_14, GPIO_MODE_OUTPUT), TAG, "configure antenna select pin");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_14, 0), TAG, "select onboard antenna");
    unit_log(PU_LOG_INFO, "XIAO ESP32-C6 onboard antenna enabled");
    return ESP_OK;
}

static bool transport_changed(const station_app_t *station)
{
    char http_type[] = "https";
    int64_t port = 1883;
    (void)pu_client_env_get_string(station->client, "PU_HTTP_TYPE", http_type, sizeof(http_type));
    (void)pu_client_env_get_int64(station->client, "PU_MQTT_PORT", &port);
    return (strcmp(http_type, "http") == 0) != station->transport.allow_http ||
           (port == 8883) != station->transport.mqtt_tls;
}

static void reload_settings(station_app_t *station)
{
    if (transport_changed(station)) {
        unit_log(PU_LOG_CRITICAL, "HTTP or MQTT transport changed. Restarting station");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    esp_err_t err = zigbee_bridge_reload_settings(station->bridge);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        unit_log(PU_LOG_INFO, "Zigbee channel, child limit or queue changes apply after restart");
    } else if (err != ESP_OK) {
        unit_log(PU_LOG_ERROR, "Could not reload Zigbee settings (%s)", esp_err_to_name(err));
    }
}

static bool running_firmware_pending(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(running, &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void supervise_station(station_app_t *station)
{
    bool pending_ota = running_firmware_pending();
    int64_t next_ota_check_ms = 0;
    bool was_online = false;
    bool publish_state = false;

    for (;;) {
        uint32_t events = 0;
        xTaskNotifyWait(0, UINT32_MAX, &events, pdMS_TO_TICKS(500));
        if (events & ENV_CHANGED) {
            reload_settings(station);
        }

        bool online = pu_client_is_connected(station->client) &&
                      zigbee_bridge_radio_ready(station->bridge);
        bool just_connected = online && !was_online;
        if (just_connected) {
            unit_log_heap();
        }
        publish_state |= (events & TOPICS_CHANGED) != 0 || just_connected;
        was_online = online;
        if (!online) {
            continue;
        }
        if (publish_state) {
            zigbee_bridge_request_state(station->bridge);
            publish_state = false;
        }
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (pending_ota && now_ms >= next_ota_check_ms) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                pending_ota = false;
                unit_log(PU_LOG_INFO, "New firmware confirmed after Zigbee and MQTT came online");
            } else {
                unit_log(PU_LOG_ERROR, "Could not confirm firmware (%s)", esp_err_to_name(err));
                next_ota_check_ms = now_ms + 10000;
            }
        }
    }
}

static esp_err_t start_station(station_app_t *station)
{
    ESP_RETURN_ON_ERROR(init_xiao_onboard_antenna(), TAG, "initialize onboard antenna");
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "initialize default NVS");
    ESP_RETURN_ON_ERROR(pu_config_provision(&station->transport), TAG, "load station .env");

    esp_zb_platform_config_t zigbee_platform = {
        .radio_config = {
            .radio_mode = ZB_RADIO_MODE_NATIVE,
        },
        .host_config = {
            .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE,
        },
    };
    ESP_RETURN_ON_ERROR(esp_zb_platform_config(&zigbee_platform), TAG, "configure Zigbee platform");

    pu_client_config_t config = PU_CLIENT_CONFIG_DEFAULT();
    config.nvs_partition = PU_CONFIG_PARTITION;
    config.nvs_namespace = PU_CONFIG_NAMESPACE;
    config.env_key = PU_ENV_KEY;
    config.schema_key = PU_TOPICS_KEY;
    config.env_max_bytes = PU_ENV_MAX_BYTES;
    config.manage_wifi = true;
    config.allow_plain_http = station->transport.allow_http;
    config.mqtt_tls = station->transport.mqtt_tls;
    config.minimum_log_level = PU_LOG_INFO;
    config.callbacks.on_input = handle_client_input;
    config.callbacks.on_config_reloaded = handle_client_config_reload;
    config.callbacks.context = station;
    ESP_RETURN_ON_ERROR(pu_client_create(&config, &station->client), TAG, "create Pepeunit client");
    ESP_RETURN_ON_ERROR(zigbee_bridge_create(station->client, &station->bridge), TAG,
                        "create Zigbee bridge");
    unit_log_bind(station->client);
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(loop_err, TAG, "create default event loop");
    }
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, handle_wifi_ip, NULL),
                        TAG, "watch Wi-Fi IP");
    ESP_RETURN_ON_ERROR(pu_client_start(station->client), TAG, "start Pepeunit client");

    // The Wi-Fi driver is initialized. Enable coexistence before waiting for an IP.
    ESP_RETURN_ON_ERROR(esp_coex_wifi_i154_enable(), TAG, "enable Wi-Fi/IEEE 802.15.4 coexistence");
    unit_log(PU_LOG_INFO, "Wi-Fi/IEEE 802.15.4 coexistence enabled");
    wait_for_wifi_ip();
    return zigbee_bridge_start(station->bridge);
}

void app_main(void)
{
    app.task = xTaskGetCurrentTaskHandle();
    esp_err_t err = start_station(&app);
    if (err != ESP_OK) {
        unit_log(PU_LOG_ERROR, "Station startup failed (%s)", esp_err_to_name(err));
        if (app.client != NULL || running_firmware_pending()) {
            vTaskDelay(pdMS_TO_TICKS(10000));
            esp_restart();
        }
        return;
    }
    supervise_station(&app);
}
