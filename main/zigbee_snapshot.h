#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "pu_client.h"

typedef struct {
    bool present;
    uint8_t extended_pan_id[8];
    uint8_t coordinator_ieee[8];
    char encrypted_key[64];
} zigbee_snapshot_network_t;

typedef struct {
    bool empty;
    bool usable;
    cJSON *devices;
    uint8_t *nvram;
    size_t nvram_size;
    zigbee_snapshot_network_t network;
} zigbee_snapshot_t;

void zigbee_snapshot_clear(zigbee_snapshot_t *snapshot);
esp_err_t zigbee_snapshot_pull(pu_client_t *client, zigbee_snapshot_t *snapshot);
esp_err_t zigbee_snapshot_radio_present(bool *present);
esp_err_t zigbee_snapshot_install_radio(const zigbee_snapshot_t *snapshot);
esp_err_t zigbee_snapshot_matches_radio(pu_client_t *client, const zigbee_snapshot_t *snapshot,
                                        bool *matches);
esp_err_t zigbee_snapshot_push(pu_client_t *client, const char *devices_json, unsigned device_count);
