#include "zigbee_bridge.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "unit_log.h"
#include "aps/esp_zigbee_aps.h"
#include "esp_zigbee_core.h"
#include "esp_zigbee_secur.h"
#include "nwk/esp_zigbee_nwk.h"
#include "zdo/esp_zigbee_zdo_command.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "zigbee_snapshot.h"

#define GATEWAY_ENDPOINT 1
#define HA_PROFILE_ID 0x0104
#define ZIGBEE_MAX_ASDU 255
#define COMMAND_QUEUE_SIZE 8
#define NETWORK_KEY_BYTES 16
#define ZB_BOOT_STORAGE_READY BIT0
#define ZB_BROADCAST_ROUTER_COORDINATOR 0xFFFC
#define MESH_REFRESH_MAX_DEVICES 64
#define MESH_REFRESH_PING_GAP_MS 250
#define ZCL_CLUSTER_ID_TIME 0x000A
#define ZCL_CMD_READ_ATTRIBUTES 0x00
#define ZCL_CMD_READ_ATTRIBUTES_RSP 0x01
#define ZCL_FC_TYPE_MASK 0x03
#define ZCL_FC_TYPE_PROFILE 0x00
#define ZCL_FC_MANUFACTURER 0x04
#define ZCL_FC_SERVER_TO_CLIENT 0x08
#define ZCL_FC_DISABLE_DEFAULT_RSP 0x10
#define ZCL_STATUS_SUCCESS 0x00
#define ZCL_STATUS_UNSUPPORTED_ATTRIBUTE 0x86
#define ZCL_DATA_TYPE_8BITMAP 0x18
#define ZCL_DATA_TYPE_UINT32 0x23
#define ZCL_DATA_TYPE_INT32 0x29
#define ZCL_DATA_TYPE_UTC_TIME 0xE2
#define ZCL_ATTR_TIME_TIME 0x0000
#define ZCL_ATTR_TIME_STATUS 0x0001
#define ZCL_ATTR_TIME_ZONE 0x0002
#define ZCL_ATTR_TIME_DST_START 0x0003
#define ZCL_ATTR_TIME_DST_END 0x0004
#define ZCL_ATTR_TIME_DST_SHIFT 0x0005
#define ZCL_ATTR_TIME_STANDARD 0x0006
#define ZCL_ATTR_TIME_LOCAL 0x0007
#define ZCL_ATTR_TIME_LAST_SET 0x0008
#define ZCL_ATTR_TIME_VALID_UNTIL 0x0009
#define ZCL_TIME_INVALID 0xFFFFFFFFu
#define UNIX_TO_ZIGBEE_EPOCH 946684800L
#define MIN_SYNCED_UNIX 1577836800L

static zigbee_bridge_t *s_bridge;
static TaskHandle_t s_sync_task;

typedef struct {
    uint8_t dst_addr_mode;
    esp_zb_addr_u dst_addr;
    uint8_t dst_endpoint;
    uint16_t profile_id;
    uint16_t cluster_id;
    uint8_t src_endpoint;
    uint8_t radius;
    uint8_t tx_options;
    uint16_t payload_length;
    uint8_t payload[ZIGBEE_MAX_ASDU];
} tx_frame_t;

typedef struct {
    uint8_t status;
    uint8_t dst_addr_mode;
    uint16_t src_short_addr;
    uint16_t dst_short_addr;
    uint8_t src_endpoint;
    uint8_t dst_endpoint;
    uint16_t profile_id;
    uint16_t cluster_id;
    uint16_t payload_length;
    bool has_source_ieee;
    uint8_t source_ieee[8];
    uint8_t payload[ZIGBEE_MAX_ASDU];
} rx_frame_t;

typedef struct {
    uint8_t channel;
    uint16_t permit_join_seconds;
    uint8_t max_children;
    uint16_t tx_queue_size;
    uint16_t rx_queue_size;
    uint32_t registry_sync_interval_seconds;
    uint8_t default_radius;
    bool default_ack;
    int32_t timezone_offset_seconds;
} zigbee_settings_t;

typedef struct {
    uint8_t *payload;
    size_t length;
} cmd_message_t;

struct zigbee_bridge {
    pu_client_t *client;
    zigbee_settings_t settings;
    QueueHandle_t tx_queue;
    QueueHandle_t rx_queue;
    QueueHandle_t cmd_queue;
    SemaphoreHandle_t registry_lock;
    EventGroupHandle_t boot_events;
    cJSON *registry;
    bool radio_from_storage;
    int64_t permit_join_until_ms;
};

typedef struct {
    zigbee_bridge_t *bridge;
    uint16_t short_address;
} interview_context_t;

static char *hex_encode(const uint8_t *data, size_t length)
{
    static const char alphabet[] = "0123456789abcdef";
    char *hex = malloc(length * 2 + 1);
    if (hex == NULL) {
        return NULL;
    }
    for (size_t index = 0; index < length; ++index) {
        hex[index * 2] = alphabet[data[index] >> 4];
        hex[index * 2 + 1] = alphabet[data[index] & 0x0f];
    }
    hex[length * 2] = '\0';
    return hex;
}

static int hex_value(char value)
{
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

static esp_err_t hex_decode(const char *hex, uint8_t *data, size_t capacity, size_t *length)
{
    if (hex == NULL || data == NULL || length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t hex_length = strlen(hex);
    if ((hex_length & 1U) != 0 || hex_length / 2 > capacity) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (size_t index = 0; index < hex_length / 2; ++index) {
        int high = hex_value(hex[index * 2]);
        int low = hex_value(hex[index * 2 + 1]);
        if (high < 0 || low < 0) {
            return ESP_ERR_INVALID_ARG;
        }
        data[index] = (uint8_t)((high << 4) | low);
    }
    *length = hex_length / 2;
    return ESP_OK;
}

static void wipe_bytes(void *data, size_t length)
{
    volatile uint8_t *bytes = data;
    while (length-- > 0) {
        *bytes++ = 0;
    }
}


static void registry_reset(zigbee_bridge_t *bridge)
{
    cJSON_Delete(bridge->registry);
    bridge->registry = cJSON_CreateObject();
    cJSON_AddArrayToObject(bridge->registry, "devices");
}


static void publish_event(zigbee_bridge_t *bridge, const char *event_name, cJSON *details)
{
    cJSON *event = cJSON_CreateObject();
    cJSON_AddStringToObject(event, "type", event_name);
    cJSON_AddNumberToObject(event, "timestamp_ms", (double)(esp_timer_get_time() / 1000));
    if (details != NULL) {
        cJSON_AddItemToObject(event, "data", details);
    }
    char *json = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    if (json != NULL) {
        pu_client_publish_to_topics(bridge->client, "zigbee_event/pepeunit", json);
        free(json);
    }
}

static cJSON *registry_devices(zigbee_bridge_t *bridge)
{
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(bridge->registry, "devices");
    if (cJSON_IsArray(devices)) {
        return devices;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(bridge->registry, "devices");
    return cJSON_AddArrayToObject(bridge->registry, "devices");
}

static bool ieee_equal(const char *left, const char *right)
{
    return left != NULL && right != NULL && strcasecmp(left, right) == 0;
}

static cJSON *registry_find_by_ieee(zigbee_bridge_t *bridge, const char *ieee_hex)
{
    if (ieee_hex == NULL) {
        return NULL;
    }
    cJSON *device = NULL;
    cJSON_ArrayForEach(device, registry_devices(bridge)) {
        cJSON *stored_ieee = cJSON_GetObjectItemCaseSensitive(device, "ieee");
        if (cJSON_IsString(stored_ieee) && ieee_equal(stored_ieee->valuestring, ieee_hex)) {
            return device;
        }
    }
    return NULL;
}

static cJSON *registry_find_by_short(zigbee_bridge_t *bridge, uint16_t short_address)
{
    cJSON *device = NULL;
    cJSON_ArrayForEach(device, registry_devices(bridge)) {
        cJSON *stored_address = cJSON_GetObjectItemCaseSensitive(device, "short_address");
        if (cJSON_IsNumber(stored_address) && stored_address->valueint == short_address) {
            return device;
        }
    }
    return NULL;
}

static void set_json_string(cJSON *object, const char *key, const char *value)
{
    cJSON_DeleteItemFromObjectCaseSensitive(object, key);
    cJSON_AddStringToObject(object, key, value);
}

static void set_json_number(cJSON *object, const char *key, double value)
{
    cJSON_DeleteItemFromObjectCaseSensitive(object, key);
    cJSON_AddNumberToObject(object, key, value);
}

static cJSON *build_network_object(zigbee_bridge_t *bridge, bool *formed)
{
    if (formed != NULL) {
        *formed = false;
    }
    cJSON *network = cJSON_CreateObject();
    if (network == NULL) {
        return NULL;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t remaining = 0;
    if (bridge->permit_join_until_ms > now_ms) {
        remaining = (bridge->permit_join_until_ms - now_ms + 999) / 1000;
        if (remaining > 254) {
            remaining = 254;
        }
    }

    uint8_t channel = bridge->settings.channel;
    uint16_t pan_id = 0;
    uint16_t coordinator_short = 0;
    uint8_t ext_pan[8] = {0};
    uint8_t coordinator_ieee[8] = {0};
    uint8_t network_key[NETWORK_KEY_BYTES] = {0};
    bool have_radio = false;
    bool have_key = false;
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(100))) {
        channel = esp_zb_get_current_channel();
        pan_id = esp_zb_get_pan_id();
        coordinator_short = esp_zb_get_short_address();
        esp_zb_get_extended_pan_id(ext_pan);
        esp_zb_get_long_address(coordinator_ieee);
        have_key = esp_zb_secur_primary_network_key_get(network_key) == ESP_OK;
        have_radio = true;
        esp_zb_lock_release();
    }

    cJSON_AddNumberToObject(network, "channel", channel);
    cJSON_AddNumberToObject(network, "permit_join_seconds", remaining);
    if (have_radio) {
        cJSON_AddNumberToObject(network, "pan_id", pan_id);
        cJSON_AddNumberToObject(network, "coordinator_short_address", coordinator_short);
        char *ext_hex = hex_encode(ext_pan, sizeof(ext_pan));
        char *ieee_hex = hex_encode(coordinator_ieee, sizeof(coordinator_ieee));
        if (ext_hex != NULL) {
            cJSON_AddStringToObject(network, "extended_pan_id", ext_hex);
        }
        if (ieee_hex != NULL) {
            cJSON_AddStringToObject(network, "coordinator_ieee", ieee_hex);
        }
        free(ext_hex);
        free(ieee_hex);
    }
    if (have_key && pan_id != 0 && pan_id != 0xFFFF && formed != NULL) {
        *formed = true;
    }
    wipe_bytes(network_key, sizeof(network_key));
    return network;
}

static void request_state_publish(void)
{
    if (s_sync_task != NULL) {
        xTaskNotifyGive(s_sync_task);
    }
}

static void persist_and_publish_state(zigbee_bridge_t *bridge)
{
    if (bridge == NULL) {
        return;
    }
    xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
    cJSON *devices = cJSON_Duplicate(registry_devices(bridge), true);
    xSemaphoreGive(bridge->registry_lock);
    if (devices == NULL) {
        return;
    }

    cJSON *state = cJSON_CreateObject();
    cJSON *mqtt_devices = cJSON_Duplicate(devices, true);
    if (state == NULL || mqtt_devices == NULL) {
        cJSON_Delete(state);
        cJSON_Delete(mqtt_devices);
        cJSON_Delete(devices);
        return;
    }
    cJSON_AddStringToObject(state, "type", "network_state");
    cJSON_AddNumberToObject(state, "version", 3);
    cJSON_AddNumberToObject(state, "updated_ms", (double)(esp_timer_get_time() / 1000));
    bool formed = false;
    cJSON *network = build_network_object(bridge, &formed);
    if (network != NULL) {
        cJSON_AddItemToObject(state, "network", network);
    }
    cJSON_AddItemToObject(state, "devices", mqtt_devices);
    char *mqtt_json = cJSON_PrintUnformatted(state);
    cJSON_Delete(state);
    if (mqtt_json != NULL) {
        pu_client_publish_to_topics(bridge->client, "zigbee_state/pepeunit", mqtt_json);
        free(mqtt_json);
    }
    if (formed) {
        (void)zigbee_snapshot_push(bridge->client, devices);
    } else {
        unit_log(PU_LOG_DEBUG, "Skip Pepeunit storage write until Zigbee network is formed");
    }
    cJSON_Delete(devices);
}


static void registry_upsert(zigbee_bridge_t *bridge, uint16_t short_address, const uint8_t ieee[8])
{
    char *ieee_hex = hex_encode(ieee, 8);
    if (ieee_hex == NULL) {
        return;
    }

    xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
    cJSON *devices = registry_devices(bridge);
    if (!cJSON_IsArray(devices)) {
        xSemaphoreGive(bridge->registry_lock);
        free(ieee_hex);
        return;
    }
    cJSON *device = registry_find_by_ieee(bridge, ieee_hex);
    if (device == NULL) {
        device = cJSON_CreateObject();
        cJSON_AddStringToObject(device, "ieee", ieee_hex);
        cJSON_AddTrueToObject(device, "trusted");
        cJSON_AddArrayToObject(device, "endpoints");
        cJSON_AddItemToArray(devices, device);
    }
    set_json_number(device, "short_address", short_address);
    set_json_string(device, "status", "joined");
    cJSON_DeleteItemFromObjectCaseSensitive(device, "trusted");
    cJSON_AddTrueToObject(device, "trusted");
    set_json_number(device, "last_seen_ms", (double)(esp_timer_get_time() / 1000));
    xSemaphoreGive(bridge->registry_lock);
    unit_log(PU_LOG_INFO, "Device joined: ieee=%s short=0x%04x", ieee_hex, short_address);
    request_state_publish();
    free(ieee_hex);
}

static void simple_descriptor_callback(
    esp_zb_zdp_status_t status, esp_zb_af_simple_desc_1_1_t *descriptor, void *user_context)
{
    interview_context_t *context = user_context;
    if (context == NULL) {
        return;
    }
    if (status == ESP_ZB_ZDP_STATUS_SUCCESS && descriptor != NULL) {
        xSemaphoreTake(context->bridge->registry_lock, portMAX_DELAY);
        cJSON *device = registry_find_by_short(context->bridge, context->short_address);
        cJSON *endpoints = device == NULL
                               ? NULL
                               : cJSON_GetObjectItemCaseSensitive(device, "endpoints");
        if (device != NULL && !cJSON_IsArray(endpoints)) {
            cJSON_DeleteItemFromObjectCaseSensitive(device, "endpoints");
            endpoints = cJSON_AddArrayToObject(device, "endpoints");
        }
        if (cJSON_IsArray(endpoints)) {
            cJSON *old_endpoint = NULL;
            int endpoint_index = 0;
            cJSON_ArrayForEach(old_endpoint, endpoints) {
                cJSON *id = cJSON_GetObjectItemCaseSensitive(old_endpoint, "id");
                if (cJSON_IsNumber(id) && id->valueint == descriptor->endpoint) {
                    cJSON_DeleteItemFromArray(endpoints, endpoint_index);
                    break;
                }
                ++endpoint_index;
            }

            cJSON *endpoint = cJSON_CreateObject();
            cJSON_AddNumberToObject(endpoint, "id", descriptor->endpoint);
            cJSON_AddNumberToObject(endpoint, "profile_id", descriptor->app_profile_id);
            cJSON_AddNumberToObject(endpoint, "device_id", descriptor->app_device_id);
            cJSON_AddNumberToObject(endpoint, "device_version", descriptor->app_device_version);
            cJSON *input = cJSON_AddArrayToObject(endpoint, "input_clusters");
            cJSON *output = cJSON_AddArrayToObject(endpoint, "output_clusters");
            for (uint8_t index = 0; index < descriptor->app_input_cluster_count; ++index) {
                cJSON_AddItemToArray(input, cJSON_CreateNumber(descriptor->app_cluster_list[index]));
            }
            for (uint8_t index = 0; index < descriptor->app_output_cluster_count; ++index) {
                cJSON_AddItemToArray(
                    output,
                    cJSON_CreateNumber(
                        descriptor->app_cluster_list[descriptor->app_input_cluster_count + index]));
            }
            cJSON_AddItemToArray(endpoints, endpoint);
            xSemaphoreGive(context->bridge->registry_lock);
            request_state_publish();
        } else {
            xSemaphoreGive(context->bridge->registry_lock);
        }
    }
    free(context);
}

static void active_endpoint_callback(
    esp_zb_zdp_status_t status, uint8_t endpoint_count, uint8_t *endpoint_list, void *user_context)
{
    interview_context_t *context = user_context;
    if (context == NULL) {
        return;
    }
    if (status == ESP_ZB_ZDP_STATUS_SUCCESS) {
        for (uint8_t index = 0; index < endpoint_count; ++index) {
            interview_context_t *endpoint_context = malloc(sizeof(*endpoint_context));
            if (endpoint_context == NULL) {
                continue;
            }
            *endpoint_context = *context;
            esp_zb_zdo_simple_desc_req_param_t request = {
                .addr_of_interest = context->short_address,
                .endpoint = endpoint_list[index],
            };
            esp_zb_zdo_simple_desc_req(&request, simple_descriptor_callback, endpoint_context);
        }
    }
    free(context);
}

static void start_device_interview(zigbee_bridge_t *bridge, uint16_t short_address)
{
    interview_context_t *context = malloc(sizeof(*context));
    if (context == NULL) {
        return;
    }
    context->bridge = bridge;
    context->short_address = short_address;
    esp_zb_zdo_active_ep_req_param_t request = {
        .addr_of_interest = short_address,
    };
    esp_zb_zdo_active_ep_req(&request, active_endpoint_callback, context);
}

static bool wall_clock_is_synced(void)
{
    return time(NULL) >= (time_t)MIN_SYNCED_UNIX;
}

static uint32_t zigbee_utc_time(void)
{
    time_t now = time(NULL);
    if (now < (time_t)UNIX_TO_ZIGBEE_EPOCH) {
        return ZCL_TIME_INVALID;
    }
    return (uint32_t)((int64_t)now - UNIX_TO_ZIGBEE_EPOCH);
}

static uint32_t zigbee_shifted_time(int32_t offset_seconds)
{
    uint32_t utc = zigbee_utc_time();
    if (utc == ZCL_TIME_INVALID) {
        return ZCL_TIME_INVALID;
    }
    int64_t shifted = (int64_t)utc + offset_seconds;
    if (shifted < 0 || shifted > (int64_t)(ZCL_TIME_INVALID - 1U)) {
        return ZCL_TIME_INVALID;
    }
    return (uint32_t)shifted;
}

static uint8_t zigbee_time_status(const zigbee_settings_t *settings)
{
    uint8_t status = 0x01;
    if (wall_clock_is_synced()) {
        status |= 0x02;
    }
    if (settings != NULL && settings->timezone_offset_seconds != 0) {
        status |= 0x04;
    }
    return status;
}

static bool put_u8(uint8_t *buffer, size_t capacity, size_t *offset, uint8_t value)
{
    if (*offset >= capacity) {
        return false;
    }
    buffer[(*offset)++] = value;
    return true;
}

static bool put_le16(uint8_t *buffer, size_t capacity, size_t *offset, uint16_t value)
{
    return put_u8(buffer, capacity, offset, (uint8_t)(value & 0xff)) &&
           put_u8(buffer, capacity, offset, (uint8_t)(value >> 8));
}

static bool put_le32(uint8_t *buffer, size_t capacity, size_t *offset, uint32_t value)
{
    return put_le16(buffer, capacity, offset, (uint16_t)(value & 0xffff)) &&
           put_le16(buffer, capacity, offset, (uint16_t)(value >> 16));
}

static bool append_time_attribute(const zigbee_settings_t *settings, uint16_t attribute_id,
                                  uint8_t *buffer, size_t capacity, size_t *offset)
{
    if (!put_le16(buffer, capacity, offset, attribute_id)) {
        return false;
    }

    uint32_t utc = zigbee_utc_time();
    int32_t zone = settings != NULL ? settings->timezone_offset_seconds : 0;
    uint32_t local = zigbee_shifted_time(zone);

    switch (attribute_id) {
    case ZCL_ATTR_TIME_TIME:
    case ZCL_ATTR_TIME_LAST_SET:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_UTC_TIME) &&
               put_le32(buffer, capacity, offset, utc);
    case ZCL_ATTR_TIME_STATUS:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_8BITMAP) &&
               put_u8(buffer, capacity, offset, zigbee_time_status(settings));
    case ZCL_ATTR_TIME_ZONE:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_INT32) &&
               put_le32(buffer, capacity, offset, (uint32_t)zone);
    case ZCL_ATTR_TIME_DST_START:
    case ZCL_ATTR_TIME_DST_END:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_UINT32) &&
               put_le32(buffer, capacity, offset, 0);
    case ZCL_ATTR_TIME_DST_SHIFT:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_INT32) &&
               put_le32(buffer, capacity, offset, 0);
    case ZCL_ATTR_TIME_STANDARD:
    case ZCL_ATTR_TIME_LOCAL:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_UTC_TIME) &&
               put_le32(buffer, capacity, offset, local);
    case ZCL_ATTR_TIME_VALID_UNTIL:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_SUCCESS) &&
               put_u8(buffer, capacity, offset, ZCL_DATA_TYPE_UTC_TIME) &&
               put_le32(buffer, capacity, offset, ZCL_TIME_INVALID);
    default:
        return put_u8(buffer, capacity, offset, ZCL_STATUS_UNSUPPORTED_ATTRIBUTE);
    }
}

static bool try_answer_time_read(zigbee_bridge_t *bridge, const esp_zb_apsde_data_ind_t *indication)
{
    if (bridge == NULL || indication == NULL || indication->asdu == NULL) {
        return false;
    }
    if (indication->cluster_id != ZCL_CLUSTER_ID_TIME || indication->asdu_length < 3) {
        return false;
    }

    const uint8_t *asdu = indication->asdu;
    uint8_t frame_control = asdu[0];
    if ((frame_control & ZCL_FC_TYPE_MASK) != ZCL_FC_TYPE_PROFILE ||
        (frame_control & ZCL_FC_MANUFACTURER) != 0 ||
        (frame_control & ZCL_FC_SERVER_TO_CLIENT) != 0) {
        return false;
    }
    uint8_t sequence = asdu[1];
    if (asdu[2] != ZCL_CMD_READ_ATTRIBUTES) {
        return false;
    }
    if (((indication->asdu_length - 3) & 1U) != 0) {
        return false;
    }

    tx_frame_t frame = {0};
    frame.dst_addr_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    frame.dst_addr.addr_short = indication->src_short_addr;
    frame.dst_endpoint = indication->src_endpoint;
    frame.profile_id = indication->profile_id != 0 ? indication->profile_id : HA_PROFILE_ID;
    frame.cluster_id = ZCL_CLUSTER_ID_TIME;
    frame.src_endpoint = indication->dst_endpoint != 0 ? indication->dst_endpoint : GATEWAY_ENDPOINT;
    frame.radius = bridge->settings.default_radius;
    frame.tx_options = bridge->settings.default_ack ? ESP_ZB_APSDE_TX_OPT_ACK_TX : 0;

    size_t offset = 0;
    if (!put_u8(frame.payload, sizeof(frame.payload), &offset,
                ZCL_FC_SERVER_TO_CLIENT | ZCL_FC_DISABLE_DEFAULT_RSP) ||
        !put_u8(frame.payload, sizeof(frame.payload), &offset, sequence) ||
        !put_u8(frame.payload, sizeof(frame.payload), &offset, ZCL_CMD_READ_ATTRIBUTES_RSP)) {
        return false;
    }

    size_t attribute_count = (indication->asdu_length - 3) / 2;
    for (size_t index = 0; index < attribute_count; ++index) {
        uint16_t attribute_id = (uint16_t)asdu[3 + index * 2] |
                                ((uint16_t)asdu[4 + index * 2] << 8);
        if (!append_time_attribute(&bridge->settings, attribute_id, frame.payload,
                                   sizeof(frame.payload), &offset)) {
            return false;
        }
    }
    frame.payload_length = (uint16_t)offset;
    if (xQueueSend(bridge->tx_queue, &frame, 0) != pdTRUE) {
        unit_log(PU_LOG_WARNING, "Time reply dropped: tx queue full");
        return false;
    }
    unit_log(PU_LOG_DEBUG, "Time read answered src=0x%04x seq=%u attrs=%u synced=%d",
             indication->src_short_addr, sequence, (unsigned)attribute_count,
             wall_clock_is_synced() ? 1 : 0);
    return true;
}

static bool aps_indication_handler(esp_zb_apsde_data_ind_t indication)
{
    if (s_bridge == NULL || indication.asdu == NULL || indication.asdu_length > ZIGBEE_MAX_ASDU) {
        return false;
    }
    if (try_answer_time_read(s_bridge, &indication)) {
        return true;
    }
    rx_frame_t frame = {
        .status = indication.status,
        .dst_addr_mode = indication.dst_addr_mode,
        .src_short_addr = indication.src_short_addr,
        .dst_short_addr = indication.dst_short_addr,
        .src_endpoint = indication.src_endpoint,
        .dst_endpoint = indication.dst_endpoint,
        .profile_id = indication.profile_id,
        .cluster_id = indication.cluster_id,
        .payload_length = (uint16_t)indication.asdu_length,
    };
    memcpy(frame.payload, indication.asdu, frame.payload_length);
    if (esp_zb_ieee_address_by_short(frame.src_short_addr, frame.source_ieee) == ESP_OK) {
        frame.has_source_ieee = true;
    }
    if (xQueueSend(s_bridge->rx_queue, &frame, 0) != pdPASS) {
        unit_log(PU_LOG_WARNING, "RX queue full; dropping APS frame");
    }
    return false;
}

static void rx_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    rx_frame_t frame;
    while (xQueueReceive(bridge->rx_queue, &frame, portMAX_DELAY) == pdTRUE) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "aps_received");
        cJSON_AddNumberToObject(root, "status", frame.status);
        cJSON_AddNumberToObject(root, "source_address", frame.src_short_addr);
        char *source_ieee = NULL;
        if (frame.has_source_ieee) {
            source_ieee = hex_encode(frame.source_ieee, sizeof(frame.source_ieee));
        }
        xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
        cJSON *device = source_ieee != NULL
                            ? registry_find_by_ieee(bridge, source_ieee)
                            : registry_find_by_short(bridge, frame.src_short_addr);
        if (device != NULL) {
            cJSON *stored_ieee = cJSON_GetObjectItemCaseSensitive(device, "ieee");
            if (source_ieee == NULL && cJSON_IsString(stored_ieee)) {
                source_ieee = strdup(stored_ieee->valuestring);
            }
            set_json_string(device, "status", "joined");
            set_json_number(device, "last_seen_ms", (double)(esp_timer_get_time() / 1000));
        }
        xSemaphoreGive(bridge->registry_lock);
        if (source_ieee != NULL) {
            cJSON_AddStringToObject(root, "source_ieee", source_ieee);
            free(source_ieee);
        }
        cJSON_AddNumberToObject(root, "destination_address", frame.dst_short_addr);
        cJSON_AddNumberToObject(root, "source_endpoint", frame.src_endpoint);
        cJSON_AddNumberToObject(root, "destination_endpoint", frame.dst_endpoint);
        cJSON_AddNumberToObject(root, "profile_id", frame.profile_id);
        cJSON_AddNumberToObject(root, "cluster_id", frame.cluster_id);
        char *payload_hex = hex_encode(frame.payload, frame.payload_length);
        if (payload_hex != NULL) {
            cJSON_AddStringToObject(root, "aps_payload_hex", payload_hex);
            free(payload_hex);
        }
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (json != NULL) {
            unit_log(PU_LOG_INFO, "APS rx src=0x%04x ep=%u cluster=0x%04x len=%u",
                     frame.src_short_addr, frame.src_endpoint, frame.cluster_id,
                     frame.payload_length);
            pu_client_publish_to_topics(bridge->client, "zigbee_event/pepeunit", json);
            free(json);
        }
    }
}

static void tx_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    tx_frame_t frame;
    while (xQueueReceive(bridge->tx_queue, &frame, portMAX_DELAY) == pdTRUE) {
        esp_zb_apsde_data_req_t request = {
            .dst_addr_mode = frame.dst_addr_mode,
            .dst_addr = frame.dst_addr,
            .dst_endpoint = frame.dst_endpoint,
            .profile_id = frame.profile_id,
            .cluster_id = frame.cluster_id,
            .src_endpoint = frame.src_endpoint,
            .asdu_length = frame.payload_length,
            .asdu = frame.payload,
            .tx_options = frame.tx_options,
            .use_alias = false,
            .radius = frame.radius,
        };
        esp_zb_lock_acquire(portMAX_DELAY);
        esp_err_t err = esp_zb_aps_data_request(&request);
        esp_zb_lock_release();
        if (err != ESP_OK) {
            cJSON *data = cJSON_CreateObject();
            cJSON_AddStringToObject(data, "error", esp_err_to_name(err));
            cJSON_AddNumberToObject(data, "destination_address", frame.dst_addr.addr_short);
            publish_event(bridge, "tx_error", data);
        }
    }
}

static esp_err_t parse_destination(cJSON *root, tx_frame_t *frame)
{
    cJSON *destination = cJSON_GetObjectItemCaseSensitive(root, "destination");
    cJSON *mode = cJSON_IsObject(destination)
                      ? cJSON_GetObjectItemCaseSensitive(destination, "mode")
                      : NULL;
    cJSON *address = cJSON_IsObject(destination)
                         ? cJSON_GetObjectItemCaseSensitive(destination, "address")
                         : NULL;
    cJSON *endpoint = cJSON_IsObject(destination)
                          ? cJSON_GetObjectItemCaseSensitive(destination, "endpoint")
                          : NULL;
    if (!cJSON_IsString(mode) || !cJSON_IsNumber(address)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(mode->valuestring, "short") == 0) {
        frame->dst_addr_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
        frame->dst_addr.addr_short = (uint16_t)address->valueint;
        if (!cJSON_IsNumber(endpoint)) {
            return ESP_ERR_INVALID_ARG;
        }
        frame->dst_endpoint = (uint8_t)endpoint->valueint;
    } else if (strcmp(mode->valuestring, "group") == 0) {
        frame->dst_addr_mode = ESP_ZB_APS_ADDR_MODE_16_GROUP_ENDP_NOT_PRESENT;
        frame->dst_addr.addr_short = (uint16_t)address->valueint;
        frame->dst_endpoint = 0;
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t parse_tx_frame(zigbee_bridge_t *bridge, const uint8_t *payload, size_t length, tx_frame_t *frame)
{
    cJSON *root = cJSON_ParseWithLength((const char *)payload, length);
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(frame, 0, sizeof(*frame));
    esp_err_t err = parse_destination(root, frame);

    cJSON *profile = cJSON_GetObjectItemCaseSensitive(root, "profile_id");
    cJSON *cluster = cJSON_GetObjectItemCaseSensitive(root, "cluster_id");
    cJSON *source_endpoint = cJSON_GetObjectItemCaseSensitive(root, "source_endpoint");
    frame->profile_id = cJSON_IsNumber(profile) ? (uint16_t)profile->valueint : HA_PROFILE_ID;
    frame->cluster_id = cJSON_IsNumber(cluster) ? (uint16_t)cluster->valueint : 0;
    frame->src_endpoint = cJSON_IsNumber(source_endpoint)
                              ? (uint8_t)source_endpoint->valueint
                              : GATEWAY_ENDPOINT;
    frame->radius = bridge->settings.default_radius;
    frame->tx_options = bridge->settings.default_ack ? ESP_ZB_APSDE_TX_OPT_ACK_TX : 0;

    cJSON *radius = cJSON_GetObjectItemCaseSensitive(root, "radius");
    cJSON *ack = cJSON_GetObjectItemCaseSensitive(root, "ack");
    if (cJSON_IsNumber(radius)) {
        frame->radius = (uint8_t)radius->valueint;
    }
    if (cJSON_IsBool(ack)) {
        frame->tx_options = cJSON_IsTrue(ack) ? ESP_ZB_APSDE_TX_OPT_ACK_TX : 0;
    }

    cJSON *aps_payload = cJSON_GetObjectItemCaseSensitive(root, "aps_payload_hex");
    cJSON *zcl = cJSON_GetObjectItemCaseSensitive(root, "zcl");
    if (err == ESP_OK && cJSON_IsString(aps_payload)) {
        size_t decoded = 0;
        err = hex_decode(aps_payload->valuestring, frame->payload, sizeof(frame->payload), &decoded);
        frame->payload_length = (uint16_t)decoded;
    } else if (err == ESP_OK && cJSON_IsObject(zcl)) {
        cJSON *frame_control = cJSON_GetObjectItemCaseSensitive(zcl, "frame_control");
        cJSON *manufacturer = cJSON_GetObjectItemCaseSensitive(zcl, "manufacturer_code");
        cJSON *sequence = cJSON_GetObjectItemCaseSensitive(zcl, "transaction_sequence");
        cJSON *command = cJSON_GetObjectItemCaseSensitive(zcl, "command_id");
        cJSON *zcl_payload = cJSON_GetObjectItemCaseSensitive(zcl, "payload_hex");
        if (!cJSON_IsNumber(frame_control) || !cJSON_IsNumber(command)) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            size_t offset = 0;
            frame->payload[offset++] = (uint8_t)frame_control->valueint;
            if (cJSON_IsNumber(manufacturer)) {
                if (offset + 2 > sizeof(frame->payload)) {
                    err = ESP_ERR_INVALID_SIZE;
                } else {
                    uint16_t code = (uint16_t)manufacturer->valueint;
                    frame->payload[offset++] = (uint8_t)(code & 0xff);
                    frame->payload[offset++] = (uint8_t)(code >> 8);
                }
            }
            if (err == ESP_OK) {
                frame->payload[offset++] = cJSON_IsNumber(sequence) ? (uint8_t)sequence->valueint : 0;
                frame->payload[offset++] = (uint8_t)command->valueint;
                size_t decoded = 0;
                if (cJSON_IsString(zcl_payload)) {
                    err = hex_decode(zcl_payload->valuestring, frame->payload + offset,
                                     sizeof(frame->payload) - offset, &decoded);
                }
                frame->payload_length = (uint16_t)(offset + decoded);
            }
        }
    } else if (err == ESP_OK) {
        err = ESP_ERR_INVALID_ARG;
    }
    cJSON_Delete(root);
    return err;
}

esp_err_t zigbee_bridge_permit_join(zigbee_bridge_t *bridge, uint16_t seconds)
{
    if (bridge == NULL || seconds > 254) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_zb_lock_acquire(portMAX_DELAY);
    esp_err_t err = esp_zb_bdb_open_network((uint8_t)seconds);
    esp_zb_lock_release();
    if (err == ESP_OK) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        bridge->permit_join_until_ms = seconds == 0 ? 0 : now_ms + (int64_t)seconds * 1000;
        request_state_publish();
    }
    unit_log(err == ESP_OK ? PU_LOG_INFO : PU_LOG_ERROR, "Permit join %s: %u s",
             esp_err_to_name(err), seconds);
    return err;
}

static void leave_callback(esp_zb_zdp_status_t status, void *user_ctx)
{
    char *ieee_hex = user_ctx;
    if (s_bridge != NULL) {
        unit_log(status == ESP_ZB_ZDP_STATUS_SUCCESS ? PU_LOG_INFO : PU_LOG_WARNING,
                 "Leave request for %s: %d", ieee_hex == NULL ? "?" : ieee_hex, (int)status);
    }
    free(ieee_hex);
}

static bool parse_ieee_or_short(cJSON *root, char **ieee_hex, uint16_t *short_address)
{
    cJSON *ieee = cJSON_GetObjectItemCaseSensitive(root, "ieee");
    cJSON *address = cJSON_GetObjectItemCaseSensitive(root, "short_address");
    *ieee_hex = NULL;
    *short_address = 0xFFFF;
    if (cJSON_IsString(ieee) && ieee->valuestring != NULL) {
        uint8_t raw[8];
        size_t length = 0;
        if (hex_decode(ieee->valuestring, raw, sizeof(raw), &length) != ESP_OK || length != 8) {
            return false;
        }
        *ieee_hex = hex_encode(raw, sizeof(raw));
        return *ieee_hex != NULL;
    }
    if (cJSON_IsNumber(address) && address->valueint >= 0 && address->valueint <= 0xFFF7) {
        *short_address = (uint16_t)address->valueint;
        return true;
    }
    return false;
}

static esp_err_t remove_trusted_device(zigbee_bridge_t *bridge, const char *ieee_hex,
                                       uint16_t short_address)
{
    uint8_t ieee[8] = {0};
    size_t ieee_length = 0;
    char *resolved_ieee = ieee_hex != NULL ? strdup(ieee_hex) : NULL;
    uint16_t resolved_short = short_address;

    xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
    cJSON *devices = registry_devices(bridge);
    int index = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, devices) {
        cJSON *stored_ieee = cJSON_GetObjectItemCaseSensitive(item, "ieee");
        cJSON *stored_short = cJSON_GetObjectItemCaseSensitive(item, "short_address");
        bool match_ieee = resolved_ieee != NULL && cJSON_IsString(stored_ieee) &&
                          ieee_equal(stored_ieee->valuestring, resolved_ieee);
        bool match_short = resolved_short != 0xFFFF && cJSON_IsNumber(stored_short) &&
                           stored_short->valueint == resolved_short;
        if (match_ieee || (resolved_ieee == NULL && match_short)) {
            if (resolved_ieee == NULL && cJSON_IsString(stored_ieee)) {
                resolved_ieee = strdup(stored_ieee->valuestring);
            }
            if (cJSON_IsNumber(stored_short)) {
                resolved_short = (uint16_t)stored_short->valueint;
            }
            cJSON_DeleteItemFromArray(devices, index);
            break;
        }
        ++index;
    }
    xSemaphoreGive(bridge->registry_lock);

    if (resolved_ieee == NULL && ieee_hex != NULL) {
        resolved_ieee = strdup(ieee_hex);
    }
    if (resolved_ieee == NULL && resolved_short != 0xFFFF &&
        esp_zb_lock_acquire(pdMS_TO_TICKS(200))) {
        uint8_t raw[8];
        if (esp_zb_ieee_address_by_short(resolved_short, raw) == ESP_OK) {
            resolved_ieee = hex_encode(raw, sizeof(raw));
        }
        esp_zb_lock_release();
    }
    if (resolved_ieee == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (hex_decode(resolved_ieee, ieee, sizeof(ieee), &ieee_length) != ESP_OK || ieee_length != 8) {
        free(resolved_ieee);
        return ESP_ERR_INVALID_ARG;
    }
    if (resolved_short == 0xFFFF && esp_zb_lock_acquire(pdMS_TO_TICKS(200))) {
        resolved_short = esp_zb_address_short_by_ieee(ieee);
        esp_zb_lock_release();
    }

    bool on_network = false;
    if (resolved_short != 0xFFFF && esp_zb_lock_acquire(pdMS_TO_TICKS(200))) {
        uint8_t probe[8];
        on_network = esp_zb_ieee_address_by_short(resolved_short, probe) == ESP_OK;
        esp_zb_lock_release();
    }
    if (on_network) {
        esp_zb_zdo_mgmt_leave_req_param_t request = {0};
        memcpy(request.device_address, ieee, sizeof(ieee));
        request.dst_nwk_addr = resolved_short;
        request.remove_children = 0;
        request.rejoin = 0;
        esp_zb_lock_acquire(portMAX_DELAY);
        esp_zb_zdo_device_leave_req(&request, leave_callback, resolved_ieee);
        resolved_ieee = NULL;
        esp_zb_lock_release();
    } else {
        unit_log(PU_LOG_INFO, "Removed %s from roster; device is not on this network",
                 resolved_ieee);
        free(resolved_ieee);
    }
    request_state_publish();
    return ESP_OK;
}

static void process_zigbee_command(zigbee_bridge_t *bridge, const uint8_t *payload, size_t length)
{
    cJSON *root = cJSON_ParseWithLength((const char *)payload, length);
    cJSON *type = root == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        unit_log(PU_LOG_WARNING, "Rejected zigbee command: missing type");
        publish_event(bridge, "command_rejected",
                      cJSON_CreateString("Missing string field: type"));
        return;
    }
    unit_log(PU_LOG_INFO, "Zigbee command: %s", type->valuestring);

    if (strcmp(type->valuestring, "aps_send") == 0) {
        tx_frame_t frame;
        esp_err_t err = parse_tx_frame(bridge, payload, length, &frame);
        if (err != ESP_OK || xQueueSend(bridge->tx_queue, &frame, 0) != pdTRUE) {
            cJSON *data = cJSON_CreateObject();
            cJSON_AddStringToObject(data, "error",
                                    err == ESP_OK ? "tx_queue_full" : esp_err_to_name(err));
            publish_event(bridge, "tx_rejected", data);
        }
    } else if (strcmp(type->valuestring, "permit_join") == 0) {
        cJSON *seconds = cJSON_GetObjectItemCaseSensitive(root, "seconds");
        uint16_t duration = cJSON_IsNumber(seconds)
                                ? (uint16_t)seconds->valueint
                                : bridge->settings.permit_join_seconds;
        esp_err_t err = zigbee_bridge_permit_join(bridge, duration);
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "seconds", duration);
        cJSON_AddStringToObject(data, "status", esp_err_to_name(err));
        publish_event(bridge, "permit_join", data);
    } else if (strcmp(type->valuestring, "remove_device") == 0) {
        char *ieee_hex = NULL;
        uint16_t short_address = 0xFFFF;
        if (!parse_ieee_or_short(root, &ieee_hex, &short_address)) {
            publish_event(bridge, "command_rejected",
                          cJSON_CreateString("remove_device requires ieee or short_address"));
        } else {
            esp_err_t err = remove_trusted_device(bridge, ieee_hex, short_address);
            cJSON *data = cJSON_CreateObject();
            if (ieee_hex != NULL) {
                cJSON_AddStringToObject(data, "ieee", ieee_hex);
            }
            if (short_address != 0xFFFF) {
                cJSON_AddNumberToObject(data, "short_address", short_address);
            }
            cJSON_AddStringToObject(data, "status", esp_err_to_name(err));
            unit_log(err == ESP_OK ? PU_LOG_INFO : PU_LOG_WARNING, "Remove device %s: %s",
                     ieee_hex != NULL ? ieee_hex : "by short address",
                     esp_err_to_name(err));
            publish_event(bridge, "remove_device", data);
        }
        free(ieee_hex);
    } else if (strcmp(type->valuestring, "get_state") == 0) {
        request_state_publish();
    } else {
        cJSON *data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "command_type", type->valuestring);
        unit_log(PU_LOG_WARNING, "Rejected unknown zigbee command: %s", type->valuestring);
        publish_event(bridge, "command_rejected", data);
    }
    cJSON_Delete(root);
}

static void command_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    cmd_message_t message;
    while (xQueueReceive(bridge->cmd_queue, &message, portMAX_DELAY) == pdTRUE) {
        if (message.payload != NULL) {
            process_zigbee_command(bridge, message.payload, message.length);
            free(message.payload);
        }
    }
}

void zigbee_bridge_handle_mqtt(
    pu_client_t *client, const char *topic_key, const char *topic,
    const uint8_t *payload, size_t length, void *context)
{
    (void)client;
    (void)topic;
    zigbee_bridge_t *bridge = context != NULL ? context : s_bridge;
    if (bridge == NULL || bridge->cmd_queue == NULL ||
        strcmp(topic_key, "zigbee_command/pepeunit") != 0 || payload == NULL) {
        return;
    }

    cmd_message_t message = {
        .payload = malloc(length + 1),
        .length = length,
    };
    if (message.payload == NULL) {
        unit_log(PU_LOG_WARNING, "Rejected zigbee command: no memory");
        return;
    }
    memcpy(message.payload, payload, length);
    message.payload[length] = '\0';
    if (xQueueSend(bridge->cmd_queue, &message, 0) != pdTRUE) {
        free(message.payload);
        unit_log(PU_LOG_WARNING, "Rejected zigbee command: command queue full");
    }
}

static void apply_snapshot_devices(zigbee_bridge_t *bridge, cJSON *devices)
{
    xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
    cJSON *copy = cJSON_IsArray(devices) ? cJSON_Duplicate(devices, true) : cJSON_CreateArray();
    if (copy == NULL) {
        xSemaphoreGive(bridge->registry_lock);
        return;
    }
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, copy) {
        cJSON_DeleteItemFromObjectCaseSensitive(item, "trusted");
        cJSON_AddTrueToObject(item, "trusted");
        if (cJSON_GetObjectItemCaseSensitive(item, "status") == NULL) {
            cJSON_AddStringToObject(item, "status", "unknown");
        }
    }
    cJSON_DeleteItemFromObjectCaseSensitive(bridge->registry, "devices");
    cJSON_AddItemToObject(bridge->registry, "devices", copy);
    xSemaphoreGive(bridge->registry_lock);
    unit_log(PU_LOG_INFO, "Roster loaded from Pepeunit storage: %d device(s)",
             cJSON_GetArraySize(copy));
}

static void registry_sync_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    zigbee_snapshot_t snapshot = {0};
    zigbee_snapshot_clear(&snapshot);

    for (;;) {
        zigbee_snapshot_clear(&snapshot);
        esp_err_t err = zigbee_snapshot_pull(bridge->client, &snapshot);
        if (err == ESP_OK) {
            break;
        }
        unit_log(PU_LOG_WARNING, "Pepeunit storage fetch failed: %s; retrying",
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    if (snapshot.usable) {
        if (zigbee_snapshot_install_radio(&snapshot) == ESP_OK) {
            bridge->radio_from_storage = true;
            apply_snapshot_devices(bridge, snapshot.devices);
        } else {
            unit_log(PU_LOG_ERROR, "Storage NVRAM could not be installed; forming a new network");
        }
    }
    zigbee_snapshot_clear(&snapshot);
    xEventGroupSetBits(bridge->boot_events, ZB_BOOT_STORAGE_READY);

    uint32_t interval_ms = bridge->settings.registry_sync_interval_seconds * 1000U;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(interval_ms));
        persist_and_publish_state(bridge);
    }
}

static size_t collect_roster_short_addresses(zigbee_bridge_t *bridge, uint16_t *addresses,
                                             size_t capacity)
{
    size_t count = 0;
    if (bridge == NULL || addresses == NULL || capacity == 0) {
        return 0;
    }
    xSemaphoreTake(bridge->registry_lock, portMAX_DELAY);
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, registry_devices(bridge)) {
        cJSON *stored_short = cJSON_GetObjectItemCaseSensitive(item, "short_address");
        if (!cJSON_IsNumber(stored_short) || stored_short->valueint <= 0 ||
            stored_short->valueint > 0xFFF7 || count >= capacity) {
            continue;
        }
        addresses[count++] = (uint16_t)stored_short->valueint;
    }
    xSemaphoreGive(bridge->registry_lock);
    return count;
}

static void announce_coordinator_alive(void)
{
    esp_zb_zdo_permit_joining_req_param_t request = {
        .dst_nwk_addr = ZB_BROADCAST_ROUTER_COORDINATOR,
        .permit_duration = 0,
        .tc_significance = 1,
    };
    esp_zb_zdo_permit_joining_req(&request, NULL, NULL);
}

static void ping_device_route(uint16_t short_address)
{
    esp_zb_zdo_ieee_addr_req_param_t request = {
        .dst_nwk_addr = short_address,
        .addr_of_interest = short_address,
        .request_type = 0,
        .start_index = 0,
    };
    esp_zb_zdo_ieee_addr_req(&request, NULL, NULL);
}

static void mesh_refresh_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        announce_coordinator_alive();
        esp_zb_lock_release();
    }
    uint16_t addresses[MESH_REFRESH_MAX_DEVICES];
    size_t count = collect_roster_short_addresses(bridge, addresses, MESH_REFRESH_MAX_DEVICES);
    unit_log(PU_LOG_INFO, "Refreshing mesh routes for %u stored device(s)", (unsigned)count);
    for (size_t index = 0; index < count; ++index) {
        vTaskDelay(pdMS_TO_TICKS(MESH_REFRESH_PING_GAP_MS));
        if (esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
            ping_device_route(addresses[index]);
            esp_zb_lock_release();
        }
    }
    vTaskDelete(NULL);
}

static void start_mesh_refresh(zigbee_bridge_t *bridge)
{
    if (bridge == NULL) {
        return;
    }
    if (xTaskCreate(mesh_refresh_task, "zb_mesh_refresh", 4096, bridge, 4, NULL) != pdPASS) {
        unit_log(PU_LOG_WARNING, "Mesh refresh task was not started");
    }
}

static void start_commissioning(uint8_t mode)
{
    esp_zb_bdb_start_top_level_commissioning(mode);
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal)
{
    uint32_t *signal_type_ptr = signal->p_app_signal;
    esp_zb_app_signal_type_t signal_type = *signal_type_ptr;
    esp_err_t status = signal->esp_err_status;

    switch (signal_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        unit_log(PU_LOG_INFO, "Zigbee stack initialized");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (status == ESP_OK && esp_zb_bdb_is_factory_new()) {
            if (s_bridge != NULL && s_bridge->radio_from_storage) {
                unit_log(PU_LOG_WARNING,
                         "Storage NVRAM was not accepted by the stack; forming a network");
            }
            unit_log(PU_LOG_INFO, "Forming new Zigbee network");
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
        } else if (status == ESP_OK) {
            unit_log(PU_LOG_INFO, "Zigbee network restored");
            request_state_publish();
            start_mesh_refresh(s_bridge);
        }
        break;
    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (status == ESP_OK) {
            unit_log(PU_LOG_INFO, "Zigbee network formed, opening for joins");
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            request_state_publish();
        } else {
            esp_zb_scheduler_alarm(start_commissioning, ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1000);
        }
        break;
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (status == ESP_OK) {
            request_state_publish();
        }
        break;
    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        if (s_bridge == NULL) {
            break;
        }
        esp_zb_zdo_signal_device_annce_params_t *params =
            esp_zb_app_signal_get_params(signal_type_ptr);
        registry_upsert(s_bridge, params->device_short_addr, params->ieee_addr);
        start_device_interview(s_bridge, params->device_short_addr);
        break;
    }
    case ESP_ZB_ZDO_SIGNAL_LEAVE_INDICATION: {
        if (s_bridge == NULL) {
            break;
        }
        esp_zb_zdo_signal_leave_indication_params_t *params =
            esp_zb_app_signal_get_params(signal_type_ptr);
        char *ieee_hex = hex_encode(params->device_addr, sizeof(params->device_addr));
        xSemaphoreTake(s_bridge->registry_lock, portMAX_DELAY);
        cJSON *devices = registry_devices(s_bridge);
        int index = 0;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, devices) {
            cJSON *stored_ieee = cJSON_GetObjectItemCaseSensitive(item, "ieee");
            cJSON *stored_short = cJSON_GetObjectItemCaseSensitive(item, "short_address");
            bool match = (ieee_hex != NULL && cJSON_IsString(stored_ieee) &&
                          ieee_equal(stored_ieee->valuestring, ieee_hex)) ||
                         (cJSON_IsNumber(stored_short) &&
                          stored_short->valueint == params->short_addr);
            if (!match) {
                ++index;
                continue;
            }
            if (params->rejoin) {
                set_json_string(item, "status", "rejoining");
            } else {
                cJSON_DeleteItemFromArray(devices, index);
            }
            break;
        }
        xSemaphoreGive(s_bridge->registry_lock);
        unit_log(PU_LOG_INFO, "Device %s short=0x%04x %s",
                 ieee_hex == NULL ? "?" : ieee_hex, params->short_addr,
                 params->rejoin ? "rejoining" : "left");
        free(ieee_hex);
        request_state_publish();
        break;
    }
    case ESP_ZB_NLME_STATUS_INDICATION: {
        esp_zb_zdo_signal_nwk_status_indication_params_t *params =
            esp_zb_app_signal_get_params(signal_type_ptr);
        const char *name = "other";
        switch (params->status) {
        case 0x00:
            name = "no_route";
            break;
        case 0x01:
            name = "tree_link_failure";
            break;
        case 0x02:
            name = "link_failure";
            break;
        case 0x07:
            name = "target_unavailable";
            break;
        case 0x08:
            name = "target_unallocated";
            break;
        case 0x09:
            name = "parent_link_failure";
            break;
        case 0x0b:
            name = "source_route_failure";
            break;
        case 0x11:
            name = "bad_frame_counter";
            break;
        case 0x12:
            name = "bad_key_sequence";
            break;
        case 0x13:
            name = "unknown_command";
            break;
        default:
            break;
        }
        unit_log(PU_LOG_INFO, "NLME nwk_status=0x%02x (%s) addr=0x%04x cmd=%u",
                 params->status, name, params->network_addr, params->unknown_command_id);
        break;
    }
    default:
        unit_log(PU_LOG_DEBUG, "Zigbee signal %s status=%s",
                 esp_zb_zdo_signal_to_string(signal_type), esp_err_to_name(status));
        break;
    }
}

static void zigbee_task(void *argument)
{
    zigbee_bridge_t *bridge = argument;
    esp_zb_cfg_t config = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg = {
            .max_children = bridge->settings.max_children,
        },
    };
    unit_log(PU_LOG_INFO, "Waiting for Pepeunit storage before starting Zigbee");
    xEventGroupWaitBits(bridge->boot_events, ZB_BOOT_STORAGE_READY, pdFALSE, pdTRUE,
                        portMAX_DELAY);
    if (bridge->radio_from_storage) {
        unit_log(PU_LOG_INFO, "Starting Zigbee from Pepeunit NVRAM snapshot");
    } else {
        unit_log(PU_LOG_INFO, "No usable Zigbee snapshot; a new network will be formed on channel %u",
                 bridge->settings.channel);
    }
    esp_zb_init(&config);
    if (bridge->radio_from_storage) {
        esp_zb_set_primary_network_channel_set(0x07FFF800U);
    } else {
        esp_zb_set_primary_network_channel_set(1UL << bridge->settings.channel);
    }

    esp_zb_ep_list_t *endpoints = esp_zb_ep_list_create();
    esp_zb_cluster_list_t *clusters = esp_zb_zcl_cluster_list_create();
    esp_zb_endpoint_config_t endpoint = {
        .endpoint = GATEWAY_ENDPOINT,
        .app_profile_id = HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_REMOTE_CONTROL_DEVICE_ID,
        .app_device_version = 0,
    };
    esp_zb_attribute_list_t *basic = esp_zb_basic_cluster_create(NULL);
    esp_zb_cluster_list_add_basic_cluster(clusters, basic, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_identify_cluster(
        clusters, esp_zb_identify_cluster_create(NULL), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_time_cluster(
        clusters, esp_zb_time_cluster_create(NULL), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_ep_list_add_gateway_ep(endpoints, clusters, endpoint);
    ESP_ERROR_CHECK(esp_zb_device_register(endpoints));
    esp_zb_aps_data_indication_handler_register(aps_indication_handler);
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
    vTaskDelete(NULL);
}

static int64_t env_int_or(pu_client_t *client, const char *key, int64_t fallback)
{
    int64_t value = 0;
    return pu_client_env_get_int64(client, key, &value) == ESP_OK ? value : fallback;
}

static esp_err_t load_zigbee_settings(pu_client_t *client, zigbee_settings_t *settings)
{
    int64_t channel = env_int_or(client, "ZIGBEE_CHANNEL", 20);
    int64_t permit_join = env_int_or(client, "ZIGBEE_PERMIT_JOIN_SECONDS", 180);
    int64_t max_children = env_int_or(client, "ZIGBEE_MAX_CHILDREN", 32);
    int64_t tx_queue_size = env_int_or(client, "ZIGBEE_TX_QUEUE_SIZE", 16);
    int64_t rx_queue_size = env_int_or(client, "ZIGBEE_RX_QUEUE_SIZE", 32);
    int64_t registry_interval = env_int_or(client, "ZIGBEE_REGISTRY_SYNC_INTERVAL", 900);
    int64_t default_radius = env_int_or(client, "ZIGBEE_DEFAULT_TX_RADIUS", 0);
    int64_t timezone_offset = env_int_or(client, "ZIGBEE_TIMEZONE_OFFSET", 0);
    bool default_ack = true;
    if (pu_client_env_get_bool(client, "ZIGBEE_DEFAULT_TX_ACK", &default_ack) != ESP_OK) {
        default_ack = true;
    }
    if (channel < 11 || channel > 26 || permit_join < 0 || permit_join > 254 ||
        max_children < 1 || max_children > UINT8_MAX ||
        tx_queue_size < 1 || tx_queue_size > UINT16_MAX ||
        rx_queue_size < 1 || rx_queue_size > UINT16_MAX ||
        registry_interval < 1 || registry_interval > UINT32_MAX / 1000U ||
        default_radius < 0 || default_radius > UINT8_MAX ||
        timezone_offset < -12 * 3600 || timezone_offset > 14 * 3600) {
        return ESP_ERR_INVALID_ARG;
    }
    *settings = (zigbee_settings_t) {
        .channel = (uint8_t)channel,
        .permit_join_seconds = (uint16_t)permit_join,
        .max_children = (uint8_t)max_children,
        .tx_queue_size = (uint16_t)tx_queue_size,
        .rx_queue_size = (uint16_t)rx_queue_size,
        .registry_sync_interval_seconds = (uint32_t)registry_interval,
        .default_radius = (uint8_t)default_radius,
        .default_ack = default_ack,
        .timezone_offset_seconds = (int32_t)timezone_offset,
    };
    return ESP_OK;
}

esp_err_t zigbee_bridge_create(pu_client_t *client, zigbee_bridge_t **output)
{
    if (client == NULL || output == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    zigbee_bridge_t *bridge = calloc(1, sizeof(*bridge));
    if (bridge == NULL) {
        return ESP_ERR_NO_MEM;
    }
    bridge->client = client;
    esp_err_t err = load_zigbee_settings(client, &bridge->settings);
    if (err != ESP_OK) {
        free(bridge);
        return err;
    }
    bridge->tx_queue = xQueueCreate(bridge->settings.tx_queue_size, sizeof(tx_frame_t));
    bridge->rx_queue = xQueueCreate(bridge->settings.rx_queue_size, sizeof(rx_frame_t));
    bridge->cmd_queue = xQueueCreate(COMMAND_QUEUE_SIZE, sizeof(cmd_message_t));
    bridge->registry_lock = xSemaphoreCreateMutex();
    bridge->boot_events = xEventGroupCreate();
    if (bridge->tx_queue == NULL || bridge->rx_queue == NULL ||
        bridge->cmd_queue == NULL || bridge->registry_lock == NULL ||
        bridge->boot_events == NULL) {
        if (bridge->tx_queue != NULL) {
            vQueueDelete(bridge->tx_queue);
        }
        if (bridge->rx_queue != NULL) {
            vQueueDelete(bridge->rx_queue);
        }
        if (bridge->cmd_queue != NULL) {
            vQueueDelete(bridge->cmd_queue);
        }
        if (bridge->registry_lock != NULL) {
            vSemaphoreDelete(bridge->registry_lock);
        }
        if (bridge->boot_events != NULL) {
            vEventGroupDelete(bridge->boot_events);
        }
        free(bridge);
        return ESP_ERR_NO_MEM;
    }
    registry_reset(bridge);
    if (bridge->registry == NULL) {
        vQueueDelete(bridge->tx_queue);
        vQueueDelete(bridge->rx_queue);
        vQueueDelete(bridge->cmd_queue);
        vSemaphoreDelete(bridge->registry_lock);
        vEventGroupDelete(bridge->boot_events);
        free(bridge);
        return ESP_ERR_NO_MEM;
    }
    s_bridge = bridge;
    *output = bridge;
    return ESP_OK;
}

static void wall_clock_synced(struct timeval *tv)
{
    (void)tv;
    unit_log(PU_LOG_INFO, "Wall clock synchronized for Zigbee Time replies");
}

static void start_wall_clock_sync(void)
{
    static bool started = false;
    if (started) {
        return;
    }
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    config.sync_cb = wall_clock_synced;
    if (esp_netif_sntp_init(&config) == ESP_OK) {
        started = true;
        unit_log(PU_LOG_INFO, "SNTP started for Zigbee Time cluster");
    } else {
        unit_log(PU_LOG_WARNING, "SNTP init failed; Time replies will stay unsynced");
    }
}

esp_err_t zigbee_bridge_start(zigbee_bridge_t *bridge)
{
    if (bridge == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    start_wall_clock_sync();
    if (xTaskCreate(registry_sync_task, "registry_sync", 12288, bridge, 3, &s_sync_task) != pdPASS ||
        xTaskCreate(zigbee_task, "zigbee", 8192, bridge, 5, NULL) != pdPASS ||
        xTaskCreate(tx_task, "zigbee_tx", 4096, bridge, 5, NULL) != pdPASS ||
        xTaskCreate(rx_task, "zigbee_rx", 6144, bridge, 5, NULL) != pdPASS ||
        xTaskCreate(command_task, "zigbee_cmd", 6144, bridge, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
