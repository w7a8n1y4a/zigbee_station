#include "pepeunit_client.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mqtt_client.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT BIT1
#define WIFI_MAXIMUM_RETRY 10
#define WIFI_CONNECT_TIMEOUT_MS 60000
#define HTTP_MAX_RESPONSE (64U * 1024U)
#define MQTT_MAX_MESSAGE (40U * 1024U)
#define MQTT_LOG_PAYLOAD_MAX 512U
#define FACTORY_APP_OFFSET 0x40000U

static const char *TAG = "pepeunit";

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    bool overflow;
} http_buffer_t;

typedef struct {
    char *topic;
    uint8_t *data;
    size_t total;
    size_t received;
} mqtt_message_t;

struct pu_client {
    pu_settings_t settings;
    cJSON *env;
    cJSON *schema;
    esp_mqtt_client_handle_t mqtt;
    EventGroupHandle_t wifi_events;
    int wifi_retry;
    volatile bool mqtt_connected;
    pu_input_handler_t input_handler;
    void *input_context;
    mqtt_message_t message;
};

static bool json_string(cJSON *root, const char *key, char *destination, size_t capacity, const char *fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    const char *value = cJSON_IsString(item) ? item->valuestring : fallback;
    if (value == NULL || strlcpy(destination, value, capacity) >= capacity) {
        return false;
    }
    return true;
}

static int json_int(cJSON *root, const char *key, int fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) ? item->valueint : fallback;
}

static bool json_bool(cJSON *root, const char *key, bool fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
}

static esp_err_t extract_unit_uuid(const char *token, char *uuid, size_t uuid_size)
{
    const char *first_dot = strchr(token, '.');
    const char *second_dot = first_dot == NULL ? NULL : strchr(first_dot + 1, '.');
    if (first_dot == NULL || second_dot == NULL || second_dot == first_dot + 1) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t encoded_length = (size_t)(second_dot - first_dot - 1);
    size_t padded_length = ((encoded_length + 3U) / 4U) * 4U;
    char *encoded = calloc(1, padded_length + 1);
    uint8_t *decoded = calloc(1, padded_length + 1);
    if (encoded == NULL || decoded == NULL) {
        free(encoded);
        free(decoded);
        return ESP_ERR_NO_MEM;
    }

    memcpy(encoded, first_dot + 1, encoded_length);
    for (size_t index = 0; index < encoded_length; ++index) {
        if (encoded[index] == '-') {
            encoded[index] = '+';
        } else if (encoded[index] == '_') {
            encoded[index] = '/';
        }
    }
    for (size_t index = encoded_length; index < padded_length; ++index) {
        encoded[index] = '=';
    }

    size_t decoded_length = 0;
    int result = mbedtls_base64_decode(decoded, padded_length, &decoded_length,
                                       (const unsigned char *)encoded, padded_length);
    free(encoded);
    if (result != 0) {
        free(decoded);
        return ESP_ERR_INVALID_ARG;
    }
    decoded[decoded_length] = '\0';

    cJSON *payload = cJSON_Parse((const char *)decoded);
    free(decoded);
    if (payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *uuid_item = cJSON_GetObjectItemCaseSensitive(payload, "uuid");
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(uuid_item) && strlcpy(uuid, uuid_item->valuestring, uuid_size) < uuid_size) {
        err = ESP_OK;
    }
    cJSON_Delete(payload);
    return err;
}

static esp_err_t parse_settings(pu_client_t *client)
{
    pu_settings_t *settings = &client->settings;
    memset(settings, 0, sizeof(*settings));

    if (!json_string(client->env, "PUC_WIFI_SSID", settings->wifi_ssid,
                     sizeof(settings->wifi_ssid), NULL) ||
        !json_string(client->env, "PUC_WIFI_PASS", settings->wifi_password,
                     sizeof(settings->wifi_password), "") ||
        !json_string(client->env, "PU_DOMAIN", settings->domain, sizeof(settings->domain), NULL) ||
        !json_string(client->env, "PU_HTTP_TYPE", settings->http_type,
                     sizeof(settings->http_type), "https") ||
        !json_string(client->env, "PU_APP_PREFIX", settings->app_prefix,
                     sizeof(settings->app_prefix), "") ||
        !json_string(client->env, "PU_API_ACTUAL_PREFIX", settings->api_prefix,
                     sizeof(settings->api_prefix), "") ||
        !json_string(client->env, "PU_MQTT_HOST", settings->mqtt_host,
                     sizeof(settings->mqtt_host), NULL) ||
        !json_string(client->env, "PU_AUTH_TOKEN", settings->auth_token,
                     sizeof(settings->auth_token), NULL) ||
        !json_string(client->env, "PU_COMMIT_VERSION", settings->commit_version,
                     sizeof(settings->commit_version), esp_app_get_description()->version)) {
        return ESP_ERR_INVALID_ARG;
    }

    settings->mqtt_port = (uint16_t)json_int(client->env, "PU_MQTT_PORT", 1883);
    settings->mqtt_keepalive = (uint16_t)json_int(client->env, "PU_MQTT_KEEPALIVE", 60);
    settings->state_interval_seconds = (uint32_t)json_int(client->env, "PU_STATE_SEND_INTERVAL", 300);
    settings->zigbee_channel = (uint8_t)json_int(client->env, "ZIGBEE_CHANNEL", 20);
    settings->zigbee_permit_join_seconds =
        (uint16_t)json_int(client->env, "ZIGBEE_PERMIT_JOIN_SECONDS", 180);
    settings->zigbee_max_children = (uint8_t)json_int(client->env, "ZIGBEE_MAX_CHILDREN", 32);
    settings->zigbee_tx_queue_size = (uint16_t)json_int(client->env, "ZIGBEE_TX_QUEUE_SIZE", 16);
    settings->zigbee_rx_queue_size = (uint16_t)json_int(client->env, "ZIGBEE_RX_QUEUE_SIZE", 32);
    settings->registry_sync_interval_seconds =
        (uint32_t)json_int(client->env, "ZIGBEE_REGISTRY_SYNC_INTERVAL", 900);
    settings->zigbee_default_radius =
        (uint8_t)json_int(client->env, "ZIGBEE_DEFAULT_TX_RADIUS", 0);
    settings->zigbee_default_ack = json_bool(client->env, "ZIGBEE_DEFAULT_TX_ACK", true);

    if (settings->zigbee_channel < 11 || settings->zigbee_channel > 26 ||
        settings->mqtt_port == 0 || settings->state_interval_seconds == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return extract_unit_uuid(settings->auth_token, settings->unit_uuid, sizeof(settings->unit_uuid));
}

esp_err_t pu_client_create(pu_client_t **output)
{
    if (output == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    pu_client_t *client = calloc(1, sizeof(*client));
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char *env_json = NULL;
    char *schema_json = NULL;
    size_t env_length = 0;
    size_t schema_length = 0;
    esp_err_t err = pu_config_load_json(PU_ENV_KEY, PU_ENV_MAX_BYTES, &env_json, &env_length);
    if (err == ESP_OK) {
        err = pu_config_load_json(PU_SCHEMA_KEY, PU_SCHEMA_MAX_BYTES, &schema_json, &schema_length);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Configuration is not provisioned: %s", esp_err_to_name(err));
        free(env_json);
        free(schema_json);
        free(client);
        return err;
    }

    client->env = cJSON_ParseWithLength(env_json, env_length);
    client->schema = cJSON_ParseWithLength(schema_json, schema_length);
    free(env_json);
    free(schema_json);
    if (client->env == NULL || client->schema == NULL) {
        pu_client_destroy(client);
        return ESP_ERR_INVALID_ARG;
    }

    err = parse_settings(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Invalid env.json: %s", esp_err_to_name(err));
        pu_client_destroy(client);
        return err;
    }

    *output = client;
    return ESP_OK;
}

void pu_client_destroy(pu_client_t *client)
{
    if (client == NULL) {
        return;
    }
    if (client->mqtt != NULL) {
        esp_mqtt_client_destroy(client->mqtt);
    }
    if (client->wifi_events != NULL) {
        vEventGroupDelete(client->wifi_events);
    }
    free(client->message.topic);
    free(client->message.data);
    cJSON_Delete(client->env);
    cJSON_Delete(client->schema);
    free(client);
}

const pu_settings_t *pu_client_settings(const pu_client_t *client)
{
    return client == NULL ? NULL : &client->settings;
}

cJSON *pu_client_schema(const pu_client_t *client)
{
    return client == NULL ? NULL : client->schema;
}

static void wifi_event_handler(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    pu_client_t *client = argument;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi station started");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        ++client->wifi_retry;
        if (client->wifi_retry <= WIFI_MAXIMUM_RETRY) {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%d), retry %d/%d",
                     event == NULL ? -1 : event->reason,
                     client->wifi_retry, WIFI_MAXIMUM_RETRY);
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "Wi-Fi connection failed after %d retries", WIFI_MAXIMUM_RETRY);
            xEventGroupSetBits(client->wifi_events, WIFI_FAILED_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        client->wifi_retry = 0;
        if (event != NULL) {
            ESP_LOGI(TAG, "Wi-Fi connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        }
        xEventGroupSetBits(client->wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_log_scan_results(const pu_client_t *client)
{
    wifi_country_t country = {0};
    if (esp_wifi_get_country(&country) == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi country=%c%c, allowed channels=%u..%u, hardware band=2.4 GHz",
                 country.cc[0], country.cc[1], country.schan,
                 country.schan + country.nchan - 1);
    }

    wifi_scan_config_t scan_config = {
        .show_hidden = true,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_count = 0;
    if (esp_wifi_scan_get_ap_num(&ap_count) != ESP_OK || ap_count == 0) {
        ESP_LOGW(TAG, "Wi-Fi scan found no 2.4 GHz access points");
        return;
    }

    wifi_ap_record_t *records = calloc(ap_count, sizeof(*records));
    if (records == NULL) {
        ESP_LOGE(TAG, "Cannot allocate Wi-Fi scan results for %u access points", ap_count);
        esp_wifi_clear_ap_list();
        return;
    }

    uint16_t records_count = ap_count;
    err = esp_wifi_scan_get_ap_records(&records_count, records);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read Wi-Fi scan results: %s", esp_err_to_name(err));
        free(records);
        return;
    }

    bool target_found = false;
    ESP_LOGI(TAG, "Wi-Fi scan found %u access points:", records_count);
    for (uint16_t index = 0; index < records_count; ++index) {
        const char *ssid = (const char *)records[index].ssid;
        ESP_LOGI(TAG, "  SSID=\"%s\" channel=%u band=2.4GHz RSSI=%d auth=%d",
                 ssid[0] == '\0' ? "<hidden>" : ssid,
                 records[index].primary, records[index].rssi, records[index].authmode);
        if (strcmp(ssid, client->settings.wifi_ssid) == 0) {
            target_found = true;
        }
    }
    ESP_LOGI(TAG, "Target SSID \"%s\" %s in scan results",
             client->settings.wifi_ssid, target_found ? "found" : "not found");
    free(records);
}

static esp_err_t wifi_connect(pu_client_t *client)
{
    client->wifi_events = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(client->wifi_events != NULL, ESP_ERR_NO_MEM, TAG, "wifi event group");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init");
    esp_err_t event_err = esp_event_loop_create_default();
    ESP_RETURN_ON_FALSE(event_err == ESP_OK || event_err == ESP_ERR_INVALID_STATE,
                        event_err, TAG, "event loop");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "esp_wifi_init");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, client, NULL),
        TAG, "wifi handler");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, client, NULL),
        TAG, "ip handler");

    wifi_config_t config = {0};
    strlcpy((char *)config.sta.ssid, client->settings.wifi_ssid, sizeof(config.sta.ssid));
    strlcpy((char *)config.sta.password, client->settings.wifi_password, sizeof(config.sta.password));
    config.sta.threshold.authmode = strlen(client->settings.wifi_password) == 0
                                        ? WIFI_AUTH_OPEN
                                        : WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "wifi mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &config), TAG, "wifi config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");

    wifi_log_scan_results(client);
    ESP_LOGI(TAG, "Connecting to Wi-Fi SSID \"%s\"", client->settings.wifi_ssid);
    ESP_RETURN_ON_ERROR(esp_wifi_connect(), TAG, "initial Wi-Fi connect");

    EventBits_t bits = xEventGroupWaitBits(client->wifi_events, WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
    if ((bits & WIFI_CONNECTED_BIT) != 0) {
        return ESP_OK;
    }
    if ((bits & WIFI_FAILED_BIT) != 0) {
        return ESP_FAIL;
    }
    ESP_LOGE(TAG, "Wi-Fi connection timed out after %d seconds",
             WIFI_CONNECT_TIMEOUT_MS / 1000);
    return ESP_ERR_TIMEOUT;
}

static const char *find_topic_key(cJSON *schema, const char *section_name, const char *topic)
{
    cJSON *section = cJSON_GetObjectItemCaseSensitive(schema, section_name);
    if (!cJSON_IsObject(section)) {
        return NULL;
    }
    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, section) {
        if (!cJSON_IsArray(entry)) {
            continue;
        }
        cJSON *url = NULL;
        cJSON_ArrayForEach(url, entry) {
            if (cJSON_IsString(url) && strcmp(url->valuestring, topic) == 0) {
                return entry->string;
            }
        }
    }
    return NULL;
}

static void log_mqtt_message(
    const char *direction, const char *topic, const void *payload, size_t length)
{
    size_t shown = length < MQTT_LOG_PAYLOAD_MAX ? length : MQTT_LOG_PAYLOAD_MAX;
    ESP_LOGI(TAG, "MQTT %s topic=\"%s\" bytes=%zu payload=%.*s%s",
             direction, topic, length, (int)shown, (const char *)payload,
             shown < length ? "...[truncated]" : "");
}

static void subscribe_section(pu_client_t *client, const char *section_name)
{
    cJSON *section = cJSON_GetObjectItemCaseSensitive(client->schema, section_name);
    if (!cJSON_IsObject(section)) {
        return;
    }
    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, section) {
        cJSON *url = NULL;
        cJSON_ArrayForEach(url, entry) {
            if (cJSON_IsString(url)) {
                int message_id = esp_mqtt_client_subscribe(client->mqtt, url->valuestring, 1);
                ESP_LOGI(TAG, "MQTT subscribe topic=\"%s\" qos=1 message_id=%d",
                         url->valuestring, message_id);
            }
        }
    }
}

static esp_err_t build_api_url(const pu_client_t *client, const char *path, char *url, size_t url_size)
{
    int written = snprintf(url, url_size, "%s://%s%s%s%s", client->settings.http_type,
                           client->settings.domain, client->settings.app_prefix,
                           client->settings.api_prefix, path);
    return written > 0 && (size_t)written < url_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static esp_err_t http_event_handler(esp_http_client_event_t *event)
{
    http_buffer_t *buffer = event->user_data;
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0 || buffer == NULL) {
        return ESP_OK;
    }
    size_t required = buffer->length + (size_t)event->data_len + 1;
    if (required > HTTP_MAX_RESPONSE) {
        buffer->overflow = true;
        return ESP_ERR_NO_MEM;
    }
    if (required > buffer->capacity) {
        size_t capacity = required < 1024 ? 1024 : required * 2;
        char *resized = realloc(buffer->data, capacity);
        if (resized == NULL) {
            buffer->overflow = true;
            return ESP_ERR_NO_MEM;
        }
        buffer->data = resized;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, event->data, event->data_len);
    buffer->length += event->data_len;
    buffer->data[buffer->length] = '\0';
    return ESP_OK;
}

static esp_err_t http_request(
    pu_client_t *client, esp_http_client_method_t method, const char *url,
    const char *body, char **response, size_t *response_length)
{
    http_buffer_t buffer = {0};
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event_handler,
        .user_data = &buffer,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    ESP_RETURN_ON_FALSE(http != NULL, ESP_ERR_NO_MEM, TAG, "http init");
    esp_http_client_set_method(http, method);
    esp_http_client_set_header(http, "accept", "application/json");
    esp_http_client_set_header(http, "x-auth-token", client->settings.auth_token);
    if (body != NULL) {
        esp_http_client_set_header(http, "content-type", "application/json");
        esp_http_client_set_post_field(http, body, strlen(body));
    }

    esp_err_t err = esp_http_client_perform(http);
    int status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    if (err == ESP_OK && (status < 200 || status >= 300)) {
        err = ESP_FAIL;
    }
    if (buffer.overflow) {
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        free(buffer.data);
        return err;
    }

    if (response != NULL) {
        if (buffer.data == NULL) {
            buffer.data = calloc(1, 1);
        }
        *response = buffer.data;
        if (response_length != NULL) {
            *response_length = buffer.length;
        }
    } else {
        free(buffer.data);
    }
    return ESP_OK;
}

static esp_err_t normalize_json_response(char **json, size_t *length)
{
    cJSON *root = cJSON_ParseWithLength(*json, *length);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (cJSON_IsString(root)) {
        char *unwrapped = strdup(root->valuestring);
        cJSON_Delete(root);
        if (unwrapped == NULL) {
            return ESP_ERR_NO_MEM;
        }
        cJSON *nested = cJSON_Parse(unwrapped);
        if (nested == NULL) {
            free(unwrapped);
            return ESP_ERR_INVALID_RESPONSE;
        }
        cJSON_Delete(nested);
        free(*json);
        *json = unwrapped;
        *length = strlen(unwrapped);
        return ESP_OK;
    }
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t download_config(pu_client_t *client, const char *path, const char *nvs_key, size_t max_size)
{
    char url[384];
    ESP_RETURN_ON_ERROR(build_api_url(client, path, url, sizeof(url)), TAG, "config URL");
    char *json = NULL;
    size_t length = 0;
    ESP_RETURN_ON_ERROR(http_request(client, HTTP_METHOD_GET, url, NULL, &json, &length),
                        TAG, "download config");
    esp_err_t err = normalize_json_response(&json, &length);
    if (err == ESP_OK) {
        err = pu_config_save_json(nvs_key, max_size, json, length);
    }
    free(json);
    return err;
}

static bool is_application_image(const uint8_t *data, size_t length)
{
    const size_t descriptor_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (data == NULL || length < descriptor_offset + sizeof(esp_app_desc_t) ||
        data[0] != ESP_IMAGE_HEADER_MAGIC) {
        return false;
    }
    const esp_app_desc_t *description = (const esp_app_desc_t *)(data + descriptor_offset);
    return description->magic_word == ESP_APP_DESC_MAGIC_WORD;
}

static esp_err_t install_firmware(pu_client_t *client, const char *url)
{
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    ESP_RETURN_ON_FALSE(http != NULL, ESP_ERR_NO_MEM, TAG, "OTA http init");
    esp_http_client_set_header(http, "x-auth-token", client->settings.auth_token);

    esp_err_t err = esp_http_client_open(http, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(http);
        return err;
    }
    int64_t content_length = esp_http_client_fetch_headers(http);
    int status = esp_http_client_get_status_code(http);
    if (content_length <= 0 || status < 200 || status >= 300) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        return ESP_ERR_INVALID_RESPONSE;
    }

    uint8_t *buffer = malloc(4096);
    if (buffer == NULL) {
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        return ESP_ERR_NO_MEM;
    }

    int received = esp_http_client_read(http, (char *)buffer, 4096);
    if (received <= 0) {
        free(buffer);
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        return ESP_ERR_INVALID_RESPONSE;
    }

    size_t image_offset = 0;
    if (!is_application_image(buffer, (size_t)received)) {
        image_offset = FACTORY_APP_OFFSET;
        if ((uint64_t)content_length <= image_offset) {
            free(buffer);
            esp_http_client_close(http);
            esp_http_client_cleanup(http);
            return ESP_ERR_INVALID_SIZE;
        }

        size_t skipped = (size_t)received;
        while (skipped < image_offset) {
            size_t requested = image_offset - skipped;
            if (requested > 4096) {
                requested = 4096;
            }
            received = esp_http_client_read(http, (char *)buffer, requested);
            if (received <= 0) {
                free(buffer);
                esp_http_client_close(http);
                esp_http_client_cleanup(http);
                return ESP_ERR_INVALID_RESPONSE;
            }
            skipped += (size_t)received;
        }
        received = esp_http_client_read(http, (char *)buffer, 4096);
        if (received <= 0 || !is_application_image(buffer, (size_t)received)) {
            free(buffer);
            esp_http_client_close(http);
            esp_http_client_cleanup(http);
            return ESP_ERR_INVALID_RESPONSE;
        }
        ESP_LOGI(TAG, "Factory image detected; installing application at offset 0x%x",
                 FACTORY_APP_OFFSET);
    }

    size_t application_length = (size_t)content_length - image_offset;
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    if (partition == NULL || application_length > partition->size) {
        free(buffer);
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_ota_handle_t ota = 0;
    err = esp_ota_begin(partition, application_length, &ota);
    if (err == ESP_OK) {
        err = esp_ota_write(ota, buffer, (size_t)received);
    }
    if (err != ESP_OK) {
        if (ota != 0) {
            esp_ota_abort(ota);
        }
        free(buffer);
        esp_http_client_close(http);
        esp_http_client_cleanup(http);
        return err;
    }
    size_t written = (size_t)received;
    while ((received = esp_http_client_read(http, (char *)buffer, 4096)) > 0) {
        err = esp_ota_write(ota, buffer, (size_t)received);
        if (err != ESP_OK) {
            break;
        }
        written += (size_t)received;
    }
    free(buffer);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    if (received < 0 || err != ESP_OK || written != application_length) {
        esp_ota_abort(ota);
        return received < 0 || written != application_length ? ESP_FAIL : err;
    }
    ESP_RETURN_ON_ERROR(esp_ota_end(ota), TAG, "validate OTA image");
    return esp_ota_set_boot_partition(partition);
}

typedef struct {
    pu_client_t *client;
    char *key;
    char *payload;
} command_job_t;

static void command_task(void *argument)
{
    command_job_t *job = argument;
    pu_client_t *client = job->client;
    esp_err_t err = ESP_OK;

    if (strcmp(job->key, "update/pepeunit") == 0) {
        cJSON *payload = cJSON_Parse(job->payload);
        cJSON *version = payload == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(payload, "PU_COMMIT_VERSION");
        cJSON *link = payload == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(payload, "COMPILED_FIRMWARE_LINK");
        if (cJSON_IsString(version) && strcmp(version->valuestring, client->settings.commit_version) == 0) {
            ESP_LOGI(TAG, "Firmware is already current");
        } else if (!cJSON_IsString(link)) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            char env_path[96];
            char schema_path[128];
            snprintf(env_path, sizeof(env_path), "/units/env/%s", client->settings.unit_uuid);
            snprintf(schema_path, sizeof(schema_path), "/units/get_current_schema/%s",
                     client->settings.unit_uuid);
            err = download_config(client, env_path, PU_ENV_KEY, PU_ENV_MAX_BYTES);
            if (err == ESP_OK) {
                err = download_config(client, schema_path, PU_SCHEMA_KEY, PU_SCHEMA_MAX_BYTES);
            }
            if (err == ESP_OK) {
                err = install_firmware(client, link->valuestring);
            }
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Firmware installed; restarting into new OTA slot");
                vTaskDelay(pdMS_TO_TICKS(250));
                esp_restart();
            }
        }
        cJSON_Delete(payload);
    } else if (strcmp(job->key, "env_update/pepeunit") == 0) {
        char path[96];
        snprintf(path, sizeof(path), "/units/env/%s", client->settings.unit_uuid);
        err = download_config(client, path, PU_ENV_KEY, PU_ENV_MAX_BYTES);
        if (err == ESP_OK) {
            esp_restart();
        }
    } else if (strcmp(job->key, "schema_update/pepeunit") == 0) {
        char path[128];
        snprintf(path, sizeof(path), "/units/get_current_schema/%s", client->settings.unit_uuid);
        err = download_config(client, path, PU_SCHEMA_KEY, PU_SCHEMA_MAX_BYTES);
        if (err == ESP_OK) {
            esp_restart();
        }
    } else if (strcmp(job->key, "log_sync/pepeunit") == 0) {
        err = pu_client_publish_key(client, "log/pepeunit", "[]");
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Command %s failed: %s", job->key, esp_err_to_name(err));
    }
    free(job->key);
    free(job->payload);
    free(job);
    vTaskDelete(NULL);
}

static void dispatch_message(pu_client_t *client, const char *topic, const uint8_t *payload, size_t length)
{
    const char *key = find_topic_key(client->schema, "input_base_topic", topic);
    if (key != NULL) {
        command_job_t *job = calloc(1, sizeof(*job));
        if (job != NULL) {
            job->client = client;
            job->key = strdup(key);
            job->payload = calloc(1, length + 1);
            if (job->key != NULL && job->payload != NULL) {
                memcpy(job->payload, payload, length);
                if (xTaskCreate(command_task, "pu_command", 8192, job, 5, NULL) == pdPASS) {
                    return;
                }
            }
            free(job->key);
            free(job->payload);
            free(job);
        }
        return;
    }

    key = find_topic_key(client->schema, "input_topic", topic);
    if (key != NULL && client->input_handler != NULL) {
        client->input_handler(key, payload, length, client->input_context);
    }
}

static void reset_mqtt_message(mqtt_message_t *message)
{
    free(message->topic);
    free(message->data);
    memset(message, 0, sizeof(*message));
}

static void mqtt_event_handler(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    pu_client_t *client = argument;
    esp_mqtt_event_handle_t event = data;

    if (id == MQTT_EVENT_CONNECTED) {
        client->mqtt_connected = true;
        ESP_LOGI(TAG, "MQTT connected to %s:%u", client->settings.mqtt_host,
                 client->settings.mqtt_port);
        subscribe_section(client, "input_base_topic");
        subscribe_section(client, "input_topic");
    } else if (id == MQTT_EVENT_SUBSCRIBED) {
        ESP_LOGI(TAG, "MQTT subscription acknowledged message_id=%d", event->msg_id);
    } else if (id == MQTT_EVENT_PUBLISHED) {
        ESP_LOGI(TAG, "MQTT PUBACK received message_id=%d", event->msg_id);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        client->mqtt_connected = false;
        ESP_LOGW(TAG, "MQTT disconnected");
    } else if (id == MQTT_EVENT_ERROR) {
        if (event != NULL && event->error_handle != NULL) {
            ESP_LOGE(TAG,
                     "MQTT error type=%d tls_esp=0x%x tls_stack=0x%x socket_errno=%d "
                     "connect_return=%d",
                     event->error_handle->error_type,
                     event->error_handle->esp_tls_last_esp_err,
                     event->error_handle->esp_tls_stack_err,
                     event->error_handle->esp_transport_sock_errno,
                     event->error_handle->connect_return_code);
        } else {
            ESP_LOGE(TAG, "MQTT transport error without details");
        }
    } else if (id == MQTT_EVENT_DATA) {
        if (event->current_data_offset == 0) {
            reset_mqtt_message(&client->message);
            if (event->total_data_len <= 0 || event->total_data_len > MQTT_MAX_MESSAGE) {
                return;
            }
            client->message.topic = strndup(event->topic, event->topic_len);
            client->message.data = malloc((size_t)event->total_data_len);
            client->message.total = (size_t)event->total_data_len;
        }
        if (client->message.topic == NULL || client->message.data == NULL ||
            (size_t)event->current_data_offset + (size_t)event->data_len > client->message.total) {
            reset_mqtt_message(&client->message);
            return;
        }
        memcpy(client->message.data + event->current_data_offset, event->data, event->data_len);
        client->message.received += (size_t)event->data_len;
        if (client->message.received == client->message.total) {
            log_mqtt_message("RX", client->message.topic,
                             client->message.data, client->message.total);
            dispatch_message(client, client->message.topic, client->message.data, client->message.total);
            reset_mqtt_message(&client->message);
        }
    }
}

static esp_err_t mqtt_start(pu_client_t *client)
{
    char uri[192];
    const char *scheme = client->settings.mqtt_port == 8883 ? "mqtts" : "mqtt";
    int length = snprintf(uri, sizeof(uri), "%s://%s:%u", scheme, client->settings.mqtt_host,
                          client->settings.mqtt_port);
    ESP_RETURN_ON_FALSE(length > 0 && (size_t)length < sizeof(uri), ESP_ERR_INVALID_SIZE, TAG, "MQTT URI");

    esp_mqtt_client_config_t config = {
        .broker.address.uri = uri,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.client_id = client->settings.unit_uuid,
        .credentials.username = client->settings.auth_token,
        .credentials.authentication.password = "",
        .session.keepalive = client->settings.mqtt_keepalive,
        .session.disable_clean_session = false,
        .network.reconnect_timeout_ms = 1000,
        .network.timeout_ms = 10000,
        .buffer.size = 4096,
        .buffer.out_size = 4096,
    };
    client->mqtt = esp_mqtt_client_init(&config);
    ESP_RETURN_ON_FALSE(client->mqtt != NULL, ESP_ERR_NO_MEM, TAG, "MQTT init");
    ESP_RETURN_ON_ERROR(
        esp_mqtt_client_register_event(client->mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, client),
        TAG, "MQTT event");
    return esp_mqtt_client_start(client->mqtt);
}

static void state_task(void *argument)
{
    pu_client_t *client = argument;
    while (true) {
        if (client->mqtt_connected) {
            cJSON *state = cJSON_CreateObject();
            cJSON_AddNumberToObject(state, "millis", (double)(esp_timer_get_time() / 1000));
            cJSON_AddNumberToObject(state, "mem_free", esp_get_free_heap_size());
            cJSON_AddNumberToObject(state, "mem_alloc",
                                    heap_caps_get_total_size(MALLOC_CAP_DEFAULT) - esp_get_free_heap_size());
            cJSON_AddNumberToObject(state, "freq", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
            cJSON_AddStringToObject(state, "pu_commit_version", client->settings.commit_version);
            cJSON_AddBoolToObject(state, "mqtt_connected", client->mqtt_connected);
            char *json = cJSON_PrintUnformatted(state);
            cJSON_Delete(state);
            if (json != NULL) {
                pu_client_publish_key(client, "state/pepeunit", json);
                free(json);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(client->settings.state_interval_seconds * 1000U));
    }
}

esp_err_t pu_client_start(pu_client_t *client, pu_input_handler_t handler, void *context)
{
    if (client == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    client->input_handler = handler;
    client->input_context = context;
    ESP_RETURN_ON_ERROR(wifi_connect(client), TAG, "Wi-Fi connect");
    ESP_RETURN_ON_ERROR(mqtt_start(client), TAG, "MQTT start");
    ESP_RETURN_ON_FALSE(xTaskCreate(state_task, "pu_state", 4096, client, 4, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "state task");
    return ESP_OK;
}

bool pu_client_is_connected(const pu_client_t *client)
{
    return client != NULL && client->mqtt_connected;
}

static esp_err_t publish_section(
    pu_client_t *client, const char *section_name, const char *topic_key,
    const void *payload, size_t length)
{
    if (client == NULL || client->mqtt == NULL || topic_key == NULL || payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *section = cJSON_GetObjectItemCaseSensitive(client->schema, section_name);
    cJSON *topics = cJSON_IsObject(section)
                        ? cJSON_GetObjectItemCaseSensitive(section, topic_key)
                        : NULL;
    if (!cJSON_IsArray(topics)) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t result = ESP_OK;
    cJSON *topic = NULL;
    cJSON_ArrayForEach(topic, topics) {
        if (cJSON_IsString(topic)) {
            int message_id =
                esp_mqtt_client_publish(client->mqtt, topic->valuestring, payload, (int)length, 1, 0);
            if (message_id < 0) {
                ESP_LOGE(TAG, "MQTT TX failed topic=\"%s\" bytes=%zu",
                         topic->valuestring, length);
                result = ESP_FAIL;
            } else {
                log_mqtt_message("TX", topic->valuestring, payload, length);
                ESP_LOGI(TAG, "MQTT TX queued message_id=%d qos=1", message_id);
            }
        }
    }
    return result;
}

esp_err_t pu_client_publish_key_binary(
    pu_client_t *client, const char *topic_key, const void *payload, size_t length)
{
    esp_err_t err = publish_section(client, "output_topic", topic_key, payload, length);
    if (err == ESP_ERR_NOT_FOUND) {
        err = publish_section(client, "output_base_topic", topic_key, payload, length);
    }
    return err;
}

esp_err_t pu_client_publish_key(pu_client_t *client, const char *topic_key, const char *payload)
{
    return pu_client_publish_key_binary(client, topic_key, payload, strlen(payload));
}

esp_err_t pu_client_set_state_storage(pu_client_t *client, const char *state_json)
{
    if (client == NULL || state_json == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[128];
    char url[384];
    snprintf(path, sizeof(path), "/units/set_state_storage/%s", client->settings.unit_uuid);
    ESP_RETURN_ON_ERROR(build_api_url(client, path, url, sizeof(url)), TAG, "state URL");
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "state", state_json);
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    ESP_RETURN_ON_FALSE(json != NULL, ESP_ERR_NO_MEM, TAG, "state JSON");
    esp_err_t err = http_request(client, HTTP_METHOD_POST, url, json, NULL, NULL);
    free(json);
    return err;
}

esp_err_t pu_client_get_state_storage(pu_client_t *client, char **state_json, size_t *length)
{
    if (client == NULL || state_json == NULL || length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[128];
    char url[384];
    snprintf(path, sizeof(path), "/units/get_state_storage/%s", client->settings.unit_uuid);
    ESP_RETURN_ON_ERROR(build_api_url(client, path, url, sizeof(url)), TAG, "state URL");
    return http_request(client, HTTP_METHOD_GET, url, NULL, state_json, length);
}
