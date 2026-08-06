#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_coex_i154.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "config_store.h"
#include "pu_client.h"
#include "zigbee_bridge.h"

/* ESP-IDF 5.4 exports this symbol but omits its prototype from esp_coex_i154.h. */
esp_err_t esp_coex_wifi_i154_enable(void);

static const char *TAG = "app";

static void handle_client_config_reload(
    pu_client_t *client, bool env_changed, bool schema_changed, void *context)
{
    (void)schema_changed;
    (void)context;
    if (env_changed) {
        pu_client_log(client, PU_LOG_INFO, "Environment updated; restarting device");
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
    }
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
    ESP_LOGI(TAG, "XIAO ESP32-C6 onboard antenna enabled");
    return ESP_OK;
}

static esp_err_t init_default_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "erase default NVS");
        err = nvs_flash_init();
    }
    return err;
}

void app_main(void)
{
    ESP_ERROR_CHECK(init_xiao_onboard_antenna());
    ESP_ERROR_CHECK(init_default_nvs());
    ESP_ERROR_CHECK(pu_config_store_init());
    bool imported_staging = false;
    if (!pu_config_is_provisioned()) {
        ESP_LOGI(TAG, "Importing env.json and schema.json from flash staging partitions");
        ESP_ERROR_CHECK(pu_config_import_staging());
        imported_staging = true;
    }

    esp_zb_platform_config_t zigbee_platform = {
        .radio_config = {
            .radio_mode = ZB_RADIO_MODE_NATIVE,
        },
        .host_config = {
            .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE,
        },
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&zigbee_platform));
    ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());
    ESP_LOGI(TAG, "Wi-Fi/IEEE 802.15.4 coexistence enabled");

    pu_client_t *client = NULL;
    pu_client_config_t client_config = PU_CLIENT_CONFIG_DEFAULT();
    client_config.nvs_partition = PU_CONFIG_PARTITION;
    client_config.nvs_namespace = PU_CONFIG_NAMESPACE;
    client_config.env_key = PU_ENV_KEY;
    client_config.schema_key = PU_SCHEMA_KEY;
    client_config.env_max_bytes = PU_ENV_MAX_BYTES;
    client_config.schema_max_bytes = PU_SCHEMA_MAX_BYTES;
    client_config.manage_wifi = true;
    client_config.allow_plain_mqtt = true;
    client_config.callbacks.on_input = zigbee_bridge_handle_mqtt;
    client_config.callbacks.on_config_reloaded = handle_client_config_reload;
    ESP_ERROR_CHECK(pu_client_create(&client_config, &client));
    if (imported_staging) {
        ESP_ERROR_CHECK(pu_config_mark_provisioned());
        esp_err_t erase_err = pu_config_erase_staging();
        if (erase_err != ESP_OK) {
            ESP_LOGW(TAG, "Could not erase config staging partitions: %s",
                     esp_err_to_name(erase_err));
        }
    }

    zigbee_bridge_t *bridge = NULL;
    ESP_ERROR_CHECK(zigbee_bridge_create(client, &bridge));
    esp_err_t client_start_err = pu_client_start(client);
    if (client_start_err != ESP_OK) {
        ESP_LOGE(TAG, "Pepeunit client startup failed: %s; restarting in 10 seconds",
                 esp_err_to_name(client_start_err));
        vTaskDelay(pdMS_TO_TICKS(10000));
        esp_restart();
        return;
    }
    ESP_ERROR_CHECK(zigbee_bridge_start(bridge));

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
        ESP_LOGI(TAG, "New firmware confirmed after successful startup");
    }
}
