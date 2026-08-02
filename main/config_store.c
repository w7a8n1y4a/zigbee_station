#include "config_store.h"

#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config_store";

esp_err_t pu_config_store_init(void)
{
    esp_err_t err = nvs_flash_init_partition(PU_CONFIG_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing incompatible %s partition", PU_CONFIG_PARTITION);
        ESP_RETURN_ON_ERROR(nvs_flash_erase_partition(PU_CONFIG_PARTITION), TAG, "erase config partition");
        err = nvs_flash_init_partition(PU_CONFIG_PARTITION);
    }
    return err;
}

esp_err_t pu_config_load_json(const char *key, size_t max_size, char **json, size_t *length)
{
    if (key == NULL || json == NULL || length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t blob_size = 0;
    err = nvs_get_blob(handle, key, NULL, &blob_size);
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }
    if (blob_size == 0 || blob_size > max_size) {
        nvs_close(handle);
        return ESP_ERR_INVALID_SIZE;
    }

    char *buffer = calloc(1, blob_size + 1);
    if (buffer == NULL) {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }

    err = nvs_get_blob(handle, key, buffer, &blob_size);
    nvs_close(handle);
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    buffer[blob_size] = '\0';
    *json = buffer;
    *length = blob_size;
    return ESP_OK;
}

esp_err_t pu_config_save_json(const char *key, size_t max_size, const char *json, size_t length)
{
    if (key == NULL || json == NULL || length == 0 || length > max_size) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_blob(handle, key, json, length);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}
