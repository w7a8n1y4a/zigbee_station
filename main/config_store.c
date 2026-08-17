#include "config_store.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "unit_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config_store";
static const char *READY_KEY = "ready";

esp_err_t pu_config_store_init(void)
{
    esp_err_t err = nvs_flash_init_partition(PU_CONFIG_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        unit_log(PU_LOG_WARNING, "Erasing incompatible %s partition", PU_CONFIG_PARTITION);
        ESP_RETURN_ON_ERROR(nvs_flash_erase_partition(PU_CONFIG_PARTITION), TAG, "erase config partition");
        err = nvs_flash_init_partition(PU_CONFIG_PARTITION);
    }
    return err;
}

bool pu_config_is_provisioned(void)
{
    nvs_handle_t handle;
    if (nvs_open_from_partition(
            PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }

    size_t env_size = 0;
    size_t schema_size = 0;
    uint8_t ready = 0;
    bool provisioned =
        nvs_get_u8(handle, READY_KEY, &ready) == ESP_OK && ready == 1 &&
        nvs_get_blob(handle, PU_ENV_KEY, NULL, &env_size) == ESP_OK &&
        nvs_get_blob(handle, PU_SCHEMA_KEY, NULL, &schema_size) == ESP_OK &&
        env_size > 0 && env_size <= PU_ENV_MAX_BYTES &&
        schema_size > 0 && schema_size <= PU_SCHEMA_MAX_BYTES;
    nvs_close(handle);
    return provisioned;
}

static esp_err_t load_staging_json(const char *label, size_t maximum_size, char **json, size_t *length)
{
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    if (partition == NULL || partition->size < maximum_size) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t *buffer = malloc(maximum_size + 1);
    if (buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_partition_read(partition, 0, buffer, maximum_size);
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    size_t json_length = 0;
    while (json_length < maximum_size && buffer[json_length] != 0xff) {
        ++json_length;
    }
    if (json_length == 0) {
        free(buffer);
        return ESP_ERR_INVALID_SIZE;
    }
    buffer[json_length] = '\0';

    cJSON *document = cJSON_ParseWithLength((const char *)buffer, json_length);
    if (!cJSON_IsObject(document)) {
        cJSON_Delete(document);
        free(buffer);
        return ESP_ERR_INVALID_ARG;
    }
    cJSON_Delete(document);
    *json = (char *)buffer;
    *length = json_length;
    return ESP_OK;
}

static esp_err_t save_json(const char *key, size_t max_size, const char *json, size_t length)
{
    if (key == NULL || json == NULL || length == 0 || length > max_size) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(
        PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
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

esp_err_t pu_config_import_staging(void)
{
    char *env_json = NULL;
    char *schema_json = NULL;
    size_t env_length = 0;
    size_t schema_length = 0;
    esp_err_t err = load_staging_json(
        PU_ENV_STAGING_PARTITION, PU_ENV_MAX_BYTES, &env_json, &env_length);
    if (err == ESP_OK) {
        err = load_staging_json(
            PU_SCHEMA_STAGING_PARTITION, PU_SCHEMA_MAX_BYTES, &schema_json, &schema_length);
    }
    if (err == ESP_OK) {
        err = save_json(PU_ENV_KEY, PU_ENV_MAX_BYTES, env_json, env_length);
    }
    if (err == ESP_OK) {
        err = save_json(PU_SCHEMA_KEY, PU_SCHEMA_MAX_BYTES, schema_json, schema_length);
    }
    free(env_json);
    free(schema_json);
    return err;
}

static esp_err_t write_staging(const char *label, const char *json, size_t length, size_t maximum)
{
    if (label == NULL || json == NULL || length == 0 || length > maximum) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    if (partition == NULL || partition->size < maximum) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t padded = (length + 3U) & ~3U;
    if (padded > partition->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buffer = malloc(padded);
    if (buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(buffer, 0xff, padded);
    memcpy(buffer, json, length);
    esp_err_t err = esp_partition_erase_range(partition, 0, partition->size);
    if (err == ESP_OK) {
        err = esp_partition_write(partition, 0, buffer, padded);
    }
    free(buffer);
    return err;
}

static esp_err_t mirror_key(const char *nvs_key, const char *label, size_t maximum)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(
        PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    size_t size = 0;
    err = nvs_get_blob(handle, nvs_key, NULL, &size);
    char *json = err == ESP_OK && size > 0 && size <= maximum ? malloc(size) : NULL;
    if (err == ESP_OK && json == NULL) {
        err = size == 0 ? ESP_ERR_INVALID_SIZE : ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        err = nvs_get_blob(handle, nvs_key, json, &size);
    }
    nvs_close(handle);
    if (err == ESP_OK) {
        err = write_staging(label, json, size, maximum);
    }
    free(json);
    return err;
}

esp_err_t pu_config_erase_staging(void)
{
    const char *labels[] = {PU_ENV_STAGING_PARTITION, PU_SCHEMA_STAGING_PARTITION};
    for (size_t index = 0; index < sizeof(labels) / sizeof(labels[0]); ++index) {
        const esp_partition_t *partition = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, labels[index]);
        if (partition == NULL) {
            return ESP_ERR_NOT_FOUND;
        }
        ESP_RETURN_ON_ERROR(
            esp_partition_erase_range(partition, 0, partition->size), TAG, "erase staging");
    }
    return ESP_OK;
}

esp_err_t pu_config_mirror_nvs_to_staging(bool env, bool schema)
{
    esp_err_t err = ESP_OK;
    if (env) {
        err = mirror_key(PU_ENV_KEY, PU_ENV_STAGING_PARTITION, PU_ENV_MAX_BYTES);
    }
    if (err == ESP_OK && schema) {
        err = mirror_key(PU_SCHEMA_KEY, PU_SCHEMA_STAGING_PARTITION, PU_SCHEMA_MAX_BYTES);
    }
    return err;
}

esp_err_t pu_config_mark_provisioned(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open_from_partition(
        PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, READY_KEY, 1);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}
