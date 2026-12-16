#include "config_store.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "pu_client.h"
#include "unit_log.h"

static const char *const STAGED_HASH_KEY = "staged_hash";

static bool dotenv_equals(const char *text, size_t length, const char *key, const char *expected)
{
    const size_t key_length = strlen(key);
    const size_t expected_length = strlen(expected);
    while (length > 0) {
        const char *newline = memchr(text, '\n', length);
        const size_t line_length = newline ? (size_t)(newline - text) : length;
        size_t end = line_length;
        if (end > 0 && text[end - 1] == '\r') {
            --end;
        }
        if (end > key_length && text[key_length] == '=' && memcmp(text, key, key_length) == 0) {
            const char *value = text + key_length + 1;
            size_t value_length = end - key_length - 1;
            if (value_length >= 2 && value[0] == '"' && value[value_length - 1] == '"') {
                ++value;
                value_length -= 2;
            }
            return value_length == expected_length && memcmp(value, expected, expected_length) == 0;
        }
        if (newline == NULL) {
            break;
        }
        text = newline + 1;
        length -= line_length + 1;
    }
    return false;
}

/* A persisted digest prevents a staged file from reverting later EnvUpdate changes. */
esp_err_t pu_config_provision(station_transport_t *transport)
{
    esp_err_t err = nvs_flash_init_partition(PU_CONFIG_PARTITION);
    if (err != ESP_OK) {
        return err;
    }
    const esp_partition_t *staging = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "env_raw");
    if (staging == NULL || staging->size != PU_ENV_MAX_BYTES) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t digest[32];
    err = esp_partition_get_sha256(staging, digest);
    if (err != ESP_OK) {
        return err;
    }

    nvs_handle_t nvs;
    err = nvs_open_from_partition(PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t imported[32];
    size_t imported_length = sizeof(imported);
    bool applied = nvs_get_blob(nvs, STAGED_HASH_KEY, imported, &imported_length) == ESP_OK &&
                   imported_length == sizeof(imported) &&
                   memcmp(digest, imported, sizeof(digest)) == 0;
    size_t stored_length = 0;
    bool have_env = nvs_get_blob(nvs, PU_ENV_KEY, NULL, &stored_length) == ESP_OK &&
                    stored_length > 0 && stored_length <= PU_ENV_MAX_BYTES;

    char *text = malloc(PU_ENV_MAX_BYTES);
    if (text == NULL) {
        nvs_close(nvs);
        return ESP_ERR_NO_MEM;
    }
    size_t length = 0;
    bool mark_imported = false;
    if (!applied || !have_env) {
        err = esp_partition_read(staging, 0, text, PU_ENV_MAX_BYTES);
        if (err != ESP_OK) {
            goto done;
        }
        length = PU_ENV_MAX_BYTES;
        while (length > 0 && (uint8_t)text[length - 1] == UINT8_MAX) {
            --length;
        }
        if (length > 0) {
            err = pu_storage_nvs_provision_env(PU_CONFIG_PARTITION, PU_CONFIG_NAMESPACE,
                                               PU_ENV_KEY, text, length, PU_ENV_MAX_BYTES);
            if (err == ESP_OK) {
                /* The new .env can belong to a different unit. */
                err = nvs_erase_key(nvs, PU_TOPICS_KEY);
                if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
                    goto done;
                }
                mark_imported = true;
            } else if (have_env && err == ESP_ERR_INVALID_RESPONSE) {
                /* A legacy JSON staging file can coexist with the V1 environment. */
                unit_log(PU_LOG_WARNING, "Ignored invalid .env staging; using saved environment");
                length = 0;
            } else {
                goto done;
            }
        } else {
            mark_imported = true;
        }
    }

    if (length == 0) {
        if (!have_env) {
            err = ESP_ERR_NOT_FOUND;
            goto done;
        }
        length = stored_length;
        err = nvs_get_blob(nvs, PU_ENV_KEY, text, &length);
        if (err != ESP_OK) {
            goto done;
        }
    }
    transport->allow_http = dotenv_equals(text, length, "PU_HTTP_TYPE", "http");
    transport->mqtt_tls = dotenv_equals(text, length, "PU_MQTT_PORT", "8883");
    if (mark_imported) {
        err = nvs_set_blob(nvs, STAGED_HASH_KEY, digest, sizeof(digest));
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
    }

done:
    free(text);
    nvs_close(nvs);
    return err;
}
