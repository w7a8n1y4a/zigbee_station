#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#define PU_CONFIG_PARTITION "pepe_cfg"
#define PU_CONFIG_NAMESPACE "pepeunit"
#define PU_ENV_STAGING_PARTITION "env_raw"
#define PU_SCHEMA_STAGING_PARTITION "schema_raw"
#define PU_ENV_KEY "env_json"
#define PU_SCHEMA_KEY "schema_json"
#define PU_ENV_MAX_BYTES (16U * 1024U)
#define PU_SCHEMA_MAX_BYTES (32U * 1024U)

esp_err_t pu_config_store_init(void);
bool pu_config_is_provisioned(void);
esp_err_t pu_config_import_staging(void);
esp_err_t pu_config_erase_staging(void);
esp_err_t pu_config_mark_provisioned(void);
esp_err_t pu_config_load_json(const char *key, size_t max_size, char **json, size_t *length);
esp_err_t pu_config_save_json(const char *key, size_t max_size, const char *json, size_t length);
