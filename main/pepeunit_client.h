#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

typedef struct {
    char wifi_ssid[33];
    char wifi_password[65];
    char domain[128];
    char http_type[8];
    char app_prefix[64];
    char api_prefix[64];
    char mqtt_host[128];
    uint16_t mqtt_port;
    uint16_t mqtt_keepalive;
    char auth_token[1536];
    char unit_uuid[40];
    char commit_version[64];
    uint32_t state_interval_seconds;
    uint8_t zigbee_channel;
    uint16_t zigbee_permit_join_seconds;
    uint8_t zigbee_max_children;
    uint16_t zigbee_tx_queue_size;
    uint16_t zigbee_rx_queue_size;
    uint32_t registry_sync_interval_seconds;
    uint8_t zigbee_default_radius;
    bool zigbee_default_ack;
} pu_settings_t;

typedef void (*pu_input_handler_t)(const char *topic_key, const uint8_t *payload, size_t length, void *context);

typedef struct pu_client pu_client_t;

esp_err_t pu_client_create(pu_client_t **client);
void pu_client_destroy(pu_client_t *client);
const pu_settings_t *pu_client_settings(const pu_client_t *client);
cJSON *pu_client_schema(const pu_client_t *client);

esp_err_t pu_client_start(pu_client_t *client, pu_input_handler_t handler, void *context);
bool pu_client_is_connected(const pu_client_t *client);
esp_err_t pu_client_publish_key(pu_client_t *client, const char *topic_key, const char *payload);
esp_err_t pu_client_publish_key_binary(
    pu_client_t *client, const char *topic_key, const void *payload, size_t length);

esp_err_t pu_client_set_state_storage(pu_client_t *client, const char *state_json);
esp_err_t pu_client_get_state_storage(pu_client_t *client, char **state_json, size_t *length);
