#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "pu_client.h"

typedef struct zigbee_bridge zigbee_bridge_t;

esp_err_t zigbee_bridge_create(pu_client_t *client, zigbee_bridge_t **bridge);
esp_err_t zigbee_bridge_start(zigbee_bridge_t *bridge);
/* Live settings are applied even when changes to startup parameters require a restart. */
esp_err_t zigbee_bridge_reload_settings(zigbee_bridge_t *bridge);
bool zigbee_bridge_radio_ready(const zigbee_bridge_t *bridge);
void zigbee_bridge_request_state(zigbee_bridge_t *bridge);
esp_err_t zigbee_bridge_permit_join(zigbee_bridge_t *bridge, uint16_t seconds);
void zigbee_bridge_handle_mqtt(
    pu_client_t *client, const char *topic_key, const char *topic,
    const uint8_t *payload, size_t length, void *context);
