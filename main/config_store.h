#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define PU_CONFIG_PARTITION "pepe_cfg"
#define PU_CONFIG_NAMESPACE "pepeunit"
#define PU_ENV_KEY "dotenv"
#define PU_TOPICS_KEY "io_topics"
#define PU_ENV_MAX_BYTES (16U * 1024U)

typedef struct {
    bool allow_http;
    bool mqtt_tls;
} station_transport_t;

esp_err_t pu_config_provision(station_transport_t *transport);
