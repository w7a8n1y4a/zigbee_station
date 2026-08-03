#include "esp_check.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_zigbee_core.h"
#include "nvs_flash.h"

#include "config_store.h"
#include "pepeunit_client.h"
#include "zigbee_bridge.h"

static const char *TAG = "app";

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

    pu_client_t *client = NULL;
    ESP_ERROR_CHECK(pu_client_create(&client));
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
    ESP_ERROR_CHECK(zigbee_bridge_start(bridge));
    ESP_ERROR_CHECK(pu_client_start(client, zigbee_bridge_handle_mqtt, bridge));

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
        ESP_LOGI(TAG, "New firmware confirmed after successful startup");
    }
}
