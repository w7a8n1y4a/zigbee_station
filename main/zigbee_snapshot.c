#include "zigbee_snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_zigbee_core.h"
#include "esp_zigbee_secur.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nwk/esp_zigbee_nwk.h"
#include "unit_log.h"

#define SNAPSHOT_VERSION 3
#define NETWORK_KEY_BYTES 16
#define ENCRYPT_KEY_MAX 128
#define NVRAM_CHUNK_BYTES 1024
#define NVRAM_PARTITION "zb_storage"
#define NVRAM_CODEC_SPARSE "sparse_ff"
#define SPARSE_FF_RUN 8
#define GCM_NONCE_BYTES 12
#define GCM_TAG_BYTES 16
#define SNAPSHOT_PREFIX_MAX 8192
#define SNAPSHOT_PREFIX_INITIAL 512U
#define SNAPSHOT_PREFIX_TAIL 16U
#define SNAPSHOT_PART_MAX 2048
#define SNAPSHOT_KEY_MAX 24
#define SNAPSHOT_UNWRAP_MAX 8
#define SNAPSHOT_WIRE_MAX (2U * 1024U * 1024U)

static void wipe(void *data, size_t length)
{
    volatile uint8_t *bytes = data;
    while (length-- > 0) {
        *bytes++ = 0;
    }
}

static bool is_json_ws(char c)
{
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

static const esp_partition_t *nvram_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                    NVRAM_PARTITION);
}

static esp_err_t read_encrypt_key(pu_client_t *client, char *value, size_t capacity)
{
    return pu_client_env_get_string(client, "PU_ENCRYPT_KEY", value, capacity);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool read_network_address(const cJSON *field, uint8_t address[8])
{
    if (!cJSON_IsString(field) || strlen(field->valuestring) != 16) {
        return false;
    }
    for (size_t i = 0; i < 8; ++i) {
        int hi = hex_nibble(field->valuestring[i * 2]);
        int lo = hex_nibble(field->valuestring[i * 2 + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        address[i] = (uint8_t)((hi << 4) | lo);
    }
    const uint8_t zero[8] = {0};
    return memcmp(address, zero, sizeof(zero)) != 0;
}

static void read_snapshot_network(const cJSON *root, zigbee_snapshot_network_t *identity)
{
    cJSON *network = cJSON_GetObjectItemCaseSensitive(root, "network");
    cJSON *ext_pan = cJSON_GetObjectItemCaseSensitive(network, "extended_pan_id");
    cJSON *ieee = cJSON_GetObjectItemCaseSensitive(network, "coordinator_ieee");
    cJSON *key = cJSON_GetObjectItemCaseSensitive(network, "network_key");
    if (!cJSON_IsString(key) || key->valuestring[0] == '\0' ||
        strlen(key->valuestring) >= sizeof(identity->encrypted_key) ||
        !read_network_address(ext_pan, identity->extended_pan_id) ||
        !read_network_address(ieee, identity->coordinator_ieee)) {
        return;
    }
    memcpy(identity->encrypted_key, key->valuestring, strlen(key->valuestring) + 1U);
    identity->present = true;
}

static cJSON *unwrap_document(cJSON *root)
{
    for (unsigned depth = 0; root != NULL && depth <= SNAPSHOT_UNWRAP_MAX; ++depth) {
        if (cJSON_IsString(root) && root->valuestring != NULL) {
            cJSON *nested = cJSON_ParseWithOpts(root->valuestring, NULL, true);
            cJSON_Delete(root);
            root = nested;
            continue;
        }
        if (!cJSON_IsObject(root)) {
            break;
        }
        if (root->child == NULL ||
            cJSON_GetObjectItemCaseSensitive(root, "network") != NULL ||
            cJSON_GetObjectItemCaseSensitive(root, "devices") != NULL ||
            cJSON_GetObjectItemCaseSensitive(root, "nvram") != NULL) {
            return root;
        }
        cJSON *state = cJSON_DetachItemFromObjectCaseSensitive(root, "state");
        cJSON_Delete(root);
        root = state;
    }
    cJSON_Delete(root);
    return NULL;
}

static void put_le16(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xff);
    dst[1] = (uint8_t)(value >> 8);
}

static bool get_le16(const uint8_t *src, size_t length, size_t *offset, uint16_t *value)
{
    if (*offset + 2 > length) {
        return false;
    }
    *value = (uint16_t)src[*offset] | ((uint16_t)src[*offset + 1] << 8);
    *offset += 2;
    return true;
}

static size_t ff_run_length(const uint8_t *src, size_t size, size_t index)
{
    size_t run = 0;
    while (index + run < size && src[index + run] == 0xff) {
        ++run;
    }
    return run;
}

static bool sparse_pack_into(const uint8_t *src, size_t size, uint8_t *dst, size_t cap,
                             size_t *out_len)
{
    size_t out = 0;
    for (size_t index = 0; index < size; ) {
        size_t run = ff_run_length(src, size, index);
        if (run >= SPARSE_FF_RUN) {
            index += run;
            continue;
        }
        size_t start = index;
        index += (run == 0) ? 1 : run;
        while (index < size && ff_run_length(src, size, index) < SPARSE_FF_RUN) {
            ++index;
        }
        size_t length = index - start;
        while (length > 0) {
            uint16_t chunk = length > 0xffffU ? 0xffffU : (uint16_t)length;
            if (start > UINT16_MAX || 4U + chunk > cap - out) {
                return false;
            }
            if (dst != NULL) {
                put_le16(dst + out, (uint16_t)start);
                put_le16(dst + out + 2U, chunk);
                memcpy(dst + out + 4U, src + start, chunk);
            }
            out += 4U + chunk;
            start += chunk;
            length -= chunk;
        }
    }
    *out_len = out;
    return true;
}

static uint8_t *sparse_pack(const uint8_t *src, size_t size, size_t *out_len)
{
    size_t packed_len = 0;
    if (size == 0 || !sparse_pack_into(src, size, NULL, size - 1U, &packed_len) ||
        packed_len == 0) {
        return NULL;
    }
    uint8_t *dst = malloc(packed_len);
    if (dst != NULL && !sparse_pack_into(src, size, dst, packed_len, out_len)) {
        wipe(dst, packed_len);
        free(dst);
        return NULL;
    }
    return dst;
}

static bool sparse_unpack(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len)
{
    memset(dst, 0xff, dst_len);
    size_t offset = 0;
    size_t written_until = 0;
    while (offset < src_len) {
        uint16_t start = 0;
        uint16_t length = 0;
        if (!get_le16(src, src_len, &offset, &start) ||
            !get_le16(src, src_len, &offset, &length) ||
            length == 0 || start < written_until || (size_t)start + length > dst_len ||
            offset + length > src_len) {
            return false;
        }
        memcpy(dst + start, src + offset, length);
        offset += length;
        written_until = (size_t)start + length;
    }
    return true;
}

static bool load_nvram_meta(const cJSON *nvram, size_t *nvram_size, size_t *packed_size,
                            size_t *chunk_bytes, bool *sparse)
{
    cJSON *size_json = cJSON_GetObjectItemCaseSensitive(nvram, "size");
    cJSON *chunk_json = cJSON_GetObjectItemCaseSensitive(nvram, "chunk_bytes");
    cJSON *codec = cJSON_GetObjectItemCaseSensitive(nvram, "codec");
    cJSON *packed_json = cJSON_GetObjectItemCaseSensitive(nvram, "packed_size");
    const esp_partition_t *partition = nvram_partition();
    *sparse = cJSON_IsString(codec) && codec->valuestring != NULL &&
              strcmp(codec->valuestring, NVRAM_CODEC_SPARSE) == 0;
    if (!cJSON_IsNumber(size_json) || !cJSON_IsNumber(chunk_json) || partition == NULL ||
        (codec != NULL && !*sparse) ||
        size_json->valuedouble != (double)partition->size || chunk_json->valueint <= 0 ||
        (size_t)chunk_json->valueint > NVRAM_CHUNK_BYTES ||
        chunk_json->valuedouble != (double)chunk_json->valueint) {
        return false;
    }
    *nvram_size = (size_t)size_json->valuedouble;
    *chunk_bytes = (size_t)chunk_json->valueint;
    if (!*sparse) {
        *packed_size = *nvram_size;
        return packed_json == NULL || (cJSON_IsNumber(packed_json) &&
                                       packed_json->valuedouble == (double)*nvram_size);
    }
    if (!cJSON_IsNumber(packed_json) || !(packed_json->valuedouble >= 1.0 &&
                                         packed_json->valuedouble <= (double)*nvram_size)) {
        return false;
    }
    *packed_size = (size_t)packed_json->valuedouble;
    return packed_json->valuedouble == (double)*packed_size;
}

static bool decode_cipher_parts(pu_client_t *client, const cJSON *parts, uint8_t *buffer,
                                size_t total, size_t chunk_bytes)
{
    char encrypt_key[ENCRYPT_KEY_MAX] = {0};
    if (read_encrypt_key(client, encrypt_key, sizeof(encrypt_key)) != ESP_OK) {
        wipe(encrypt_key, sizeof(encrypt_key));
        return false;
    }
    int part_count = cJSON_GetArraySize(parts);
    size_t offset = 0;
    bool ok = true;
    for (int index = 0; ok && index < part_count && offset < total; ++index) {
        cJSON *part = cJSON_GetArrayItem(parts, index);
        uint8_t *plain = NULL;
        size_t plain_length = 0;
        const size_t limit = total - offset < chunk_bytes ? total - offset : chunk_bytes;
        if (!cJSON_IsString(part) || strlen(part->valuestring) >= SNAPSHOT_PART_MAX ||
            pu_crypto_aes_gcm_decode(encrypt_key, part->valuestring, &plain, &plain_length) !=
                ESP_OK ||
            plain == NULL || plain_length != limit) {
            ok = false;
        } else {
            memcpy(buffer + offset, plain, plain_length);
            offset += plain_length;
        }
        if (plain != NULL) {
            wipe(plain, plain_length);
            free(plain);
        }
    }
    wipe(encrypt_key, sizeof(encrypt_key));
    return ok && offset == total;
}

static bool decode_nvram_object(pu_client_t *client, const cJSON *nvram, uint8_t **data,
                                size_t *size)
{
    size_t nvram_size = 0;
    size_t packed_size = 0;
    size_t chunk_bytes = 0;
    bool sparse = false;
    cJSON *parts = cJSON_GetObjectItemCaseSensitive(nvram, "parts");
    if (!load_nvram_meta(nvram, &nvram_size, &packed_size, &chunk_bytes, &sparse) ||
        !cJSON_IsArray(parts)) {
        return false;
    }
    int part_count = cJSON_GetArraySize(parts);
    size_t needed_parts =
        packed_size == 0 ? 0 : (packed_size + chunk_bytes - 1U) / chunk_bytes;
    if (part_count < 0 || (size_t)part_count != needed_parts) {
        return false;
    }

    uint8_t *packed = malloc(packed_size);
    if (packed == NULL) {
        return false;
    }
    if (!decode_cipher_parts(client, parts, packed, packed_size, chunk_bytes)) {
        wipe(packed, packed_size);
        free(packed);
        return false;
    }
    if (!sparse) {
        *data = packed;
        *size = packed_size;
        return true;
    }

    uint8_t *raw = malloc(nvram_size);
    bool ok = raw != NULL && sparse_unpack(packed, packed_size, raw, nvram_size);
    wipe(packed, packed_size);
    free(packed);
    if (!ok) {
        if (raw != NULL) {
            wipe(raw, nvram_size);
            free(raw);
        }
        return false;
    }
    *data = raw;
    *size = nvram_size;
    return true;
}

typedef enum {
    PARTS_PREFIX,
    PARTS_OPEN,
    PARTS_VALUE,
    PARTS_IN_STRING,
    PARTS_SEPARATOR,
    PARTS_END,
} parts_stage_t;

typedef struct {
    pu_client_t *client;
    size_t wire_len;
    char *prefix;
    size_t prefix_len;
    size_t prefix_capacity;
    char key[SNAPSHOT_KEY_MAX];
    size_t key_len;
    char part[SNAPSHOT_PART_MAX];
    size_t part_len;
    char encrypt_key[ENCRYPT_KEY_MAX];
    uint8_t *packed;
    size_t packed_off;
    size_t nvram_size;
    size_t packed_size;
    size_t chunk_bytes;
    cJSON *devices;
    zigbee_snapshot_network_t network;
    int brace_depth;
    int unwrap_layers;
    int document_layer;
    unsigned wrapper_braces;
    unsigned snapshot_braces;
    parts_stage_t parts_stage;
    bool unwrap_esc[SNAPSHOT_UNWRAP_MAX];
    bool in_string;
    bool str_escape;
    bool collecting_key;
    bool maybe_key;
    bool after_state_colon;
    bool begun;
    bool after_nvram_colon;
    bool in_nvram_object;
    bool nested_wrap;
    bool sparse;
    esp_err_t error;
} snapshot_pull_t;

static cJSON *parse_closed_prefix(snapshot_pull_t *p)
{
    int braces = 0;
    bool in_string = false;
    bool escape = false;
    for (size_t index = 0; index < p->prefix_len; ++index) {
        char c = p->prefix[index];
        if (in_string) {
            if (escape) {
                escape = false;
            } else if (c == '\\') {
                escape = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++braces;
        } else if (c == '}') {
            --braces;
        }
    }

    char close[SNAPSHOT_PREFIX_TAIL];
    size_t n = 0;
    close[n++] = '[';
    close[n++] = ']';
    while (braces > 0 && n + 1 < sizeof(close)) {
        close[n++] = '}';
        --braces;
    }
    close[n] = '\0';

    size_t total = p->prefix_len + n;
    memcpy(p->prefix + p->prefix_len, close, n + 1U);
    return unwrap_document(cJSON_ParseWithLengthOpts(p->prefix, total + 1U, NULL, true));
}

static esp_err_t begin_parts(snapshot_pull_t *p)
{
    cJSON *root = parse_closed_prefix(p);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    free(p->prefix);
    p->prefix = NULL;
    cJSON *devices = cJSON_DetachItemFromObjectCaseSensitive(root, "devices");
    p->devices = cJSON_IsArray(devices) ? devices : NULL;
    if (!cJSON_IsArray(devices)) {
        cJSON_Delete(devices);
    }
    cJSON *nvram = cJSON_GetObjectItemCaseSensitive(root, "nvram");
    bool ok = p->devices != NULL &&
              load_nvram_meta(nvram, &p->nvram_size, &p->packed_size, &p->chunk_bytes, &p->sparse);
    read_snapshot_network(root, &p->network);
    cJSON_Delete(root);
    if (!ok) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    p->packed = malloc(p->packed_size);
    if (p->packed == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = read_encrypt_key(p->client, p->encrypt_key, sizeof(p->encrypt_key));
    if (err != ESP_OK) {
        return err;
    }
    p->snapshot_braces = (unsigned)p->brace_depth;
    p->parts_stage = PARTS_OPEN;
    return ESP_OK;
}

static bool accept_part(snapshot_pull_t *p)
{
    if (p->packed_off >= p->packed_size) {
        return false;
    }
    uint8_t *plain = NULL;
    size_t plain_length = 0;
    if (pu_crypto_aes_gcm_decode(p->encrypt_key, p->part, &plain, &plain_length) != ESP_OK) {
        return false;
    }
    const size_t remaining = p->packed_size - p->packed_off;
    const size_t expected = remaining < p->chunk_bytes ? remaining : p->chunk_bytes;
    bool ok = plain != NULL && plain_length == expected;
    if (ok) {
        memcpy(p->packed + p->packed_off, plain, plain_length);
        p->packed_off += plain_length;
    }
    if (plain != NULL) {
        wipe(plain, plain_length);
        free(plain);
    }
    return ok;
}

static void fail_pull(snapshot_pull_t *p, bool overflow)
{
    p->error = overflow ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_RESPONSE;
}

static void reset_snapshot_document(snapshot_pull_t *p)
{
    p->prefix_len = 0;
    p->brace_depth = 0;
    p->in_string = false;
    p->str_escape = false;
    p->collecting_key = false;
    p->maybe_key = false;
    p->after_nvram_colon = false;
    p->in_nvram_object = false;
    p->key_len = 0;
    p->key[0] = '\0';
}

static bool decode_json_escape(char *byte)
{
    char c = *byte;
    if (c == 'n') {
        *byte = '\n';
    } else if (c == 'r') {
        *byte = '\r';
    } else if (c == 't') {
        *byte = '\t';
    } else if (c == 'b') {
        *byte = '\b';
    } else if (c == 'f') {
        *byte = '\f';
    } else if (c != '"' && c != '\\' && c != '/') {
        return false;
    }
    return true;
}

static bool push_state_string_wrap(snapshot_pull_t *p)
{
    if (p->unwrap_layers >= SNAPSHOT_UNWRAP_MAX) {
        return false;
    }
    if (p->unwrap_layers > 0) {
        p->nested_wrap = true;
    }
    reset_snapshot_document(p);
    p->unwrap_esc[p->unwrap_layers] = false;
    p->unwrap_layers++;
    p->document_layer = p->unwrap_layers;
    return true;
}

static void feed_parts(snapshot_pull_t *p, char c)
{
    if (p->parts_stage == PARTS_IN_STRING) {
        if (c == '"') {
            p->part[p->part_len] = '\0';
            if (!accept_part(p)) {
                fail_pull(p, false);
                return;
            }
            p->parts_stage = PARTS_SEPARATOR;
        } else if (p->part_len + 1U >= sizeof(p->part)) {
            fail_pull(p, true);
        } else if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                   (c >= 'a' && c <= 'z') || c == '+' || c == '/' || c == '=' || c == '.') {
            p->part[p->part_len++] = c;
        } else {
            fail_pull(p, false);
        }
        return;
    }
    if (is_json_ws(c)) {
        return;
    }
    if (p->parts_stage == PARTS_OPEN && c == '[') {
        p->parts_stage = PARTS_VALUE;
    } else if (p->parts_stage == PARTS_VALUE && c == '"') {
        p->part_len = 0;
        p->parts_stage = PARTS_IN_STRING;
    } else if (p->parts_stage == PARTS_SEPARATOR && c == ',' && p->packed_off < p->packed_size) {
        p->parts_stage = PARTS_VALUE;
    } else if (p->parts_stage == PARTS_SEPARATOR && c == ']' && p->packed_off == p->packed_size) {
        p->parts_stage = PARTS_END;
    } else if (p->parts_stage == PARTS_END && c == '}' && p->snapshot_braces > 0) {
        --p->snapshot_braces;
    } else {
        fail_pull(p, false);
    }
}

static void feed_json_byte(snapshot_pull_t *p, char c)
{
    if (p->parts_stage != PARTS_PREFIX) {
        feed_parts(p, c);
        return;
    }

    if (p->prefix_len + 1U >= SNAPSHOT_PREFIX_MAX) {
        unit_log(PU_LOG_ERROR, "Snapshot header exceeded %u bytes before nvram parts",
                 (unsigned)SNAPSHOT_PREFIX_MAX);
        fail_pull(p, true);
        return;
    }
    if (p->prefix_len + 1U + SNAPSHOT_PREFIX_TAIL > p->prefix_capacity) {
        size_t capacity = p->prefix_capacity == 0 ? SNAPSHOT_PREFIX_INITIAL : p->prefix_capacity * 2U;
        if (capacity > SNAPSHOT_PREFIX_MAX + SNAPSHOT_PREFIX_TAIL) {
            capacity = SNAPSHOT_PREFIX_MAX + SNAPSHOT_PREFIX_TAIL;
        }
        char *prefix = realloc(p->prefix, capacity);
        if (prefix == NULL) {
            p->error = ESP_ERR_NO_MEM;
            return;
        }
        p->prefix = prefix;
        p->prefix_capacity = capacity;
    }
    p->prefix[p->prefix_len++] = c;

    if (p->in_string) {
        if (p->str_escape) {
            p->str_escape = false;
            if (p->collecting_key && p->key_len + 1U < sizeof(p->key)) {
                p->key[p->key_len++] = c;
            }
            return;
        }
        if (c == '\\') {
            p->str_escape = true;
            return;
        }
        if (c == '"') {
            p->in_string = false;
            if (p->collecting_key) {
                p->key[p->key_len] = '\0';
                p->maybe_key = true;
                p->collecting_key = false;
            }
            return;
        }
        if (p->collecting_key && p->key_len + 1U < sizeof(p->key)) {
            p->key[p->key_len++] = c;
        }
        return;
    }

    if (c == '"') {
        p->in_string = true;
        p->str_escape = false;
        p->collecting_key = true;
        p->key_len = 0;
        p->key[0] = '\0';
        return;
    }
    if (c == '{') {
        ++p->brace_depth;
        if (p->after_nvram_colon && p->brace_depth == 2) {
            p->in_nvram_object = true;
        }
    } else if (c == '}') {
        if (p->brace_depth == 2) {
            p->in_nvram_object = false;
        }
        --p->brace_depth;
    }
    if (!is_json_ws(c)) {
        p->after_nvram_colon = false;
    }

    if (!p->maybe_key) {
        return;
    }
    if (is_json_ws(c)) {
        return;
    }
    p->maybe_key = false;
    if (c != ':') {
        return;
    }
    if (p->brace_depth == 1 && strcmp(p->key, "state") == 0) {
        p->after_state_colon = true;
    } else if (p->brace_depth == 1 && strcmp(p->key, "nvram") == 0) {
        p->after_nvram_colon = true;
    } else if (p->brace_depth == 2 && p->in_nvram_object && strcmp(p->key, "parts") == 0) {
        p->error = begin_parts(p);
    }
}

static void feed_wire_byte(snapshot_pull_t *p, char c)
{
    if (p->error != ESP_OK) {
        return;
    }

    int layer = 0;
    while (layer < p->unwrap_layers) {
        if ((unsigned char)c < 0x20U) {
            fail_pull(p, false);
            return;
        }
        if (p->unwrap_esc[layer]) {
            p->unwrap_esc[layer] = false;
            if (!decode_json_escape(&c)) {
                fail_pull(p, false);
                return;
            }
            layer++;
            continue;
        }
        if (c == '\\') {
            p->unwrap_esc[layer] = true;
            return;
        }
        if (c == '"') {
            if (p->unwrap_layers == p->document_layer && p->parts_stage != PARTS_PREFIX &&
                (p->parts_stage != PARTS_END || p->snapshot_braces != 0)) {
                fail_pull(p, false);
            }
            p->unwrap_layers = layer;
            memset(p->unwrap_esc, 0, sizeof(p->unwrap_esc));
            return;
        }
        layer++;
    }

    if (p->unwrap_layers < p->document_layer) {
        if (c == '}' && p->wrapper_braces > 0) {
            --p->wrapper_braces;
        } else if (!is_json_ws(c)) {
            fail_pull(p, false);
        }
        return;
    }

    if (p->after_state_colon) {
        if (is_json_ws(c)) {
            return;
        }
        p->after_state_colon = false;
        if (c == '"') {
            if (!push_state_string_wrap(p)) {
                fail_pull(p, false);
            } else {
                ++p->wrapper_braces;
            }
            return;
        }
    }

    if (!p->begun) {
        if (is_json_ws(c)) {
            return;
        }
        p->begun = true;
        if (c == '"') {
            if (!push_state_string_wrap(p)) {
                fail_pull(p, false);
            }
            return;
        }
    }

    feed_json_byte(p, c);
}

static esp_err_t snapshot_feed(void *context, const void *data, size_t length)
{
    snapshot_pull_t *p = context;
    if (length > SNAPSHOT_WIRE_MAX - p->wire_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    p->wire_len += length;
    const char *bytes = data;
    for (size_t index = 0; index < length; ++index) {
        if (bytes[index] == '\0') {
            return ESP_ERR_INVALID_RESPONSE;
        }
        feed_wire_byte(p, bytes[index]);
        if (p->error != ESP_OK) {
            return p->error;
        }
    }
    return ESP_OK;
}

static void snapshot_pull_release(snapshot_pull_t *p)
{
    if (p == NULL) {
        return;
    }
    cJSON_Delete(p->devices);
    free(p->prefix);
    if (p->packed != NULL) {
        wipe(p->packed, p->packed_size);
        free(p->packed);
    }
    wipe(p->encrypt_key, sizeof(p->encrypt_key));
    wipe(p->part, p->part_len);
    free(p);
}

static esp_err_t apply_decoded_nvram(zigbee_snapshot_t *snapshot, cJSON *devices, uint8_t *nvram,
                                    size_t nvram_size)
{
    if (!cJSON_IsArray(devices) || nvram == NULL || nvram_size == 0 ||
        ff_run_length(nvram, nvram_size, 0) == nvram_size) {
        cJSON_Delete(devices);
        if (nvram != NULL) {
            wipe(nvram, nvram_size);
            free(nvram);
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    snapshot->devices = devices;
    snapshot->nvram = nvram;
    snapshot->nvram_size = nvram_size;
    snapshot->usable = true;
    snapshot->empty = false;
    unit_log(PU_LOG_INFO, "Pepeunit storage has Zigbee NVRAM (%u bytes, %d device(s))",
             (unsigned)nvram_size, cJSON_GetArraySize(devices));
    return ESP_OK;
}

static bool finish_streamed_nvram(snapshot_pull_t *p, uint8_t **nvram, size_t *nvram_size)
{
    if (p->parts_stage != PARTS_END || p->snapshot_braces != 0 || p->packed_off != p->packed_size) {
        return false;
    }
    if (!p->sparse) {
        *nvram = p->packed;
        *nvram_size = p->packed_size;
        p->packed = NULL;
        return true;
    }
    uint8_t *raw = malloc(p->nvram_size);
    bool ok = raw != NULL && sparse_unpack(p->packed, p->packed_size, raw, p->nvram_size);
    wipe(p->packed, p->packed_size);
    free(p->packed);
    p->packed = NULL;
    if (!ok) {
        if (raw != NULL) {
            wipe(raw, p->nvram_size);
            free(raw);
        }
        return false;
    }
    *nvram = raw;
    *nvram_size = p->nvram_size;
    return true;
}

typedef struct {
    const char *encrypt_key;
    const char *header;
    const char *devices_json;
    const char *nvram_intro;
    const uint8_t *packed;
    size_t packed_len;
    const char *suffix;
} snapshot_body_t;

static esp_err_t emit_text(pu_stream_emit_t emit, void *ctx, const char *text)
{
    return text == NULL ? ESP_OK : emit(ctx, text, strlen(text));
}

static esp_err_t emit_nvram_parts(snapshot_body_t *body, pu_stream_emit_t emit, void *ctx)
{
    bool first = true;
    esp_err_t err = ESP_OK;
    for (size_t offset = 0; err == ESP_OK && offset < body->packed_len;
         offset += NVRAM_CHUNK_BYTES) {
        size_t chunk = body->packed_len - offset;
        if (chunk > NVRAM_CHUNK_BYTES) {
            chunk = NVRAM_CHUNK_BYTES;
        }
        char *wire = NULL;
        err = pu_crypto_aes_gcm_encode(body->encrypt_key, body->packed + offset, chunk, &wire);
        if (err != ESP_OK || wire == NULL) {
            err = err == ESP_OK ? ESP_FAIL : err;
        } else {
            if (!first) {
                err = emit(ctx, ",", 1);
            }
            first = false;
            if (err == ESP_OK) {
                err = emit(ctx, "\"", 1);
            }
            if (err == ESP_OK) {
                err = emit(ctx, wire, strlen(wire));
            }
            if (err == ESP_OK) {
                err = emit(ctx, "\"", 1);
            }
        }
        free(wire);
    }
    return err;
}

static esp_err_t write_snapshot_inner(void *context, pu_stream_emit_t emit, void *emit_ctx)
{
    snapshot_body_t *body = context;
    esp_err_t err = emit_text(emit, emit_ctx, body->header);
    if (err == ESP_OK) {
        err = emit_text(emit, emit_ctx, body->devices_json);
    }
    if (err == ESP_OK) {
        err = emit_text(emit, emit_ctx, body->nvram_intro);
    }
    if (err == ESP_OK) {
        err = emit_nvram_parts(body, emit, emit_ctx);
    }
    if (err == ESP_OK) {
        err = emit_text(emit, emit_ctx, body->suffix);
    }
    return err;
}

static size_t base64_chars(size_t n)
{
    return 4U * ((n + 2U) / 3U);
}

static size_t gcm_wire_chars(size_t plaintext)
{
    return base64_chars(GCM_NONCE_BYTES) + 1U + base64_chars(plaintext + GCM_TAG_BYTES);
}

static size_t nvram_parts_json_bytes(size_t packed_len)
{
    size_t n = 0;
    bool first = true;
    for (size_t offset = 0; offset < packed_len; offset += NVRAM_CHUNK_BYTES) {
        size_t chunk = packed_len - offset;
        if (chunk > NVRAM_CHUNK_BYTES) {
            chunk = NVRAM_CHUNK_BYTES;
        }
        if (!first) {
            n += 1U;
        }
        first = false;
        n += 2U + gcm_wire_chars(chunk);
    }
    return n;
}

void zigbee_snapshot_clear(zigbee_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return;
    }
    cJSON_Delete(snapshot->devices);
    if (snapshot->nvram != NULL) {
        wipe(snapshot->nvram, snapshot->nvram_size);
        free(snapshot->nvram);
    }
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->empty = true;
}

esp_err_t zigbee_snapshot_pull(pu_client_t *client, zigbee_snapshot_t *snapshot)
{
    if (client == NULL || snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    zigbee_snapshot_clear(snapshot);
    snapshot->empty = false;

    snapshot_pull_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    p->client = client;
    esp_err_t err = pu_client_get_state_storage_stream(client, snapshot_feed, p);
    if (err != ESP_OK) {
        snapshot_pull_release(p);
        return err;
    }
    if (!p->begun || p->unwrap_layers != 0 || p->wrapper_braces != 0) {
        snapshot_pull_release(p);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (p->nested_wrap) {
        unit_log(PU_LOG_WARNING,
                 "Pepeunit storage wraps the Zigbee snapshot in multiple JSON layers");
    }

    if (p->parts_stage != PARTS_PREFIX) {
        uint8_t *nvram = NULL;
        size_t nvram_size = 0;
        if (!finish_streamed_nvram(p, &nvram, &nvram_size)) {
            snapshot_pull_release(p);
            return ESP_ERR_INVALID_RESPONSE;
        }
        err = apply_decoded_nvram(snapshot, p->devices, nvram, nvram_size);
        if (err == ESP_OK) {
            snapshot->network = p->network;
        }
        p->devices = NULL;
        snapshot_pull_release(p);
        return err;
    }

    if (p->prefix_len == 0) {
        snapshot->empty = true;
        unit_log(PU_LOG_INFO, "Pepeunit storage is empty");
        snapshot_pull_release(p);
        return ESP_OK;
    }

    p->prefix[p->prefix_len] = '\0';
    cJSON *root = unwrap_document(cJSON_ParseWithLengthOpts(p->prefix, p->prefix_len + 1U,
                                                            NULL, true));
    snapshot_pull_release(p);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (root->child == NULL) {
        snapshot->empty = true;
        cJSON_Delete(root);
        unit_log(PU_LOG_INFO, "Pepeunit storage is empty");
        return ESP_OK;
    }

    cJSON *devices = cJSON_DetachItemFromObjectCaseSensitive(root, "devices");
    cJSON *nvram = cJSON_GetObjectItemCaseSensitive(root, "nvram");
    uint8_t *nvram_data = NULL;
    size_t nvram_size = 0;
    if (!cJSON_IsObject(nvram) || !decode_nvram_object(client, nvram, &nvram_data, &nvram_size)) {
        cJSON_Delete(devices);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }
    err = apply_decoded_nvram(snapshot, devices, nvram_data, nvram_size);
    if (err == ESP_OK) {
        read_snapshot_network(root, &snapshot->network);
    }
    cJSON_Delete(root);
    return err;
}

static esp_err_t compare_radio(const esp_partition_t *partition, const uint8_t *nvram, bool *same)
{
    uint8_t buffer[256];
    *same = false;
    for (size_t offset = 0; offset < partition->size; offset += sizeof(buffer)) {
        size_t length = partition->size - offset;
        if (length > sizeof(buffer)) {
            length = sizeof(buffer);
        }
        esp_err_t err = esp_partition_read(partition, offset, buffer, length);
        bool matches = err == ESP_OK && (nvram != NULL ? memcmp(buffer, nvram + offset, length) == 0 :
                                                       ff_run_length(buffer, length, 0) == length);
        wipe(buffer, sizeof(buffer));
        if (!matches) {
            return err;
        }
    }
    *same = true;
    return ESP_OK;
}

esp_err_t zigbee_snapshot_radio_present(bool *present)
{
    if (present == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *present = false;
    const esp_partition_t *partition = nvram_partition();
    if (partition == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    bool erased = false;
    esp_err_t err = compare_radio(partition, NULL, &erased);
    if (err == ESP_OK) {
        *present = !erased;
    }
    return err;
}

esp_err_t zigbee_snapshot_install_radio(const zigbee_snapshot_t *snapshot)
{
    if (snapshot == NULL || !snapshot->usable || snapshot->nvram == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    const esp_partition_t *partition = nvram_partition();
    if (partition == NULL || snapshot->nvram_size != partition->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    bool same = false;
    esp_err_t err = compare_radio(partition, snapshot->nvram, &same);
    if (err != ESP_OK) {
        return err;
    }
    if (same) {
        unit_log(PU_LOG_INFO, "Local Zigbee NVRAM matches Pepeunit storage");
        return ESP_OK;
    }
    err = esp_partition_erase_range(partition, 0, partition->size);
    if (err == ESP_OK) {
        err = esp_partition_write(partition, 0, snapshot->nvram, snapshot->nvram_size);
    }
    if (err == ESP_OK) {
        err = compare_radio(partition, snapshot->nvram, &same);
        if (err == ESP_OK && !same) {
            err = ESP_ERR_INVALID_CRC;
        }
    }
    if (err == ESP_OK) {
        unit_log(PU_LOG_INFO, "Installed Zigbee NVRAM from Pepeunit storage");
    } else {
        unit_log(PU_LOG_ERROR, "Failed to install Zigbee NVRAM: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t zigbee_snapshot_matches_radio(pu_client_t *client, const zigbee_snapshot_t *snapshot,
                                        bool *matches)
{
    if (client == NULL || snapshot == NULL || matches == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *matches = false;
    if (!snapshot->usable || !snapshot->network.present) {
        return ESP_OK;
    }
    uint8_t extended_pan_id[8] = {0};
    uint8_t coordinator_ieee[8] = {0};
    uint8_t local_key[NETWORK_KEY_BYTES] = {0};
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(200))) {
        return ESP_ERR_TIMEOUT;
    }
    esp_zb_get_extended_pan_id(extended_pan_id);
    esp_zb_get_long_address(coordinator_ieee);
    bool same_identity =
        memcmp(extended_pan_id, snapshot->network.extended_pan_id, sizeof(extended_pan_id)) == 0 &&
        memcmp(coordinator_ieee, snapshot->network.coordinator_ieee, sizeof(coordinator_ieee)) == 0;
    esp_err_t err = same_identity ? esp_zb_secur_primary_network_key_get(local_key) : ESP_OK;
    esp_zb_lock_release();

    if (err == ESP_OK && same_identity) {
        char encrypt_key[ENCRYPT_KEY_MAX] = {0};
        uint8_t *remote_key = NULL;
        size_t remote_key_size = 0;
        err = read_encrypt_key(client, encrypt_key, sizeof(encrypt_key));
        if (err == ESP_OK) {
            err = pu_crypto_aes_gcm_decode(encrypt_key, snapshot->network.encrypted_key,
                                          &remote_key, &remote_key_size);
        }
        wipe(encrypt_key, sizeof(encrypt_key));
        if (err == ESP_OK && (remote_key == NULL || remote_key_size != sizeof(local_key))) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
        if (err == ESP_OK) {
            uint8_t difference = 0;
            for (size_t i = 0; i < sizeof(local_key); ++i) {
                difference |= local_key[i] ^ remote_key[i];
            }
            *matches = difference == 0;
        }
        if (remote_key != NULL) {
            wipe(remote_key, remote_key_size);
            free(remote_key);
        }
    }
    wipe(local_key, sizeof(local_key));
    return err;
}

esp_err_t zigbee_snapshot_push(pu_client_t *client, const char *devices_json, unsigned device_count)
{
    if (client == NULL || devices_json == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_partition_t *partition = nvram_partition();
    if (partition == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *nvram = malloc(partition->size);
    if (nvram == NULL) {
        return ESP_ERR_NO_MEM;
    }

    uint8_t channel = 0;
    uint16_t pan_id = 0;
    uint8_t ext_pan[8] = {0};
    uint8_t ieee[8] = {0};
    uint8_t network_key[NETWORK_KEY_BYTES] = {0};
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(200))) {
        free(nvram);
        return ESP_ERR_TIMEOUT;
    }
    channel = esp_zb_get_current_channel();
    pan_id = esp_zb_get_pan_id();
    esp_zb_get_extended_pan_id(ext_pan);
    esp_zb_get_long_address(ieee);
    esp_err_t key_err = esp_zb_secur_primary_network_key_get(network_key);
    esp_err_t read_err = esp_partition_read(partition, 0, nvram, partition->size);
    esp_zb_lock_release();

    if (key_err != ESP_OK || pan_id == 0 || pan_id == 0xFFFF || channel < 11 || channel > 26) {
        wipe(network_key, sizeof(network_key));
        wipe(nvram, partition->size);
        free(nvram);
        return ESP_ERR_INVALID_STATE;
    }
    if (read_err != ESP_OK) {
        wipe(network_key, sizeof(network_key));
        wipe(nvram, partition->size);
        free(nvram);
        return read_err;
    }
    if (ff_run_length(nvram, partition->size, 0) == partition->size) {
        wipe(network_key, sizeof(network_key));
        wipe(nvram, partition->size);
        free(nvram);
        return ESP_ERR_INVALID_STATE;
    }

    char encrypt_key[ENCRYPT_KEY_MAX] = {0};
    char *key_wire = NULL;
    esp_err_t err = read_encrypt_key(client, encrypt_key, sizeof(encrypt_key));
    if (err == ESP_OK) {
        err = pu_crypto_aes_gcm_encode(encrypt_key, network_key, NETWORK_KEY_BYTES, &key_wire);
    }
    wipe(network_key, sizeof(network_key));
    if (err != ESP_OK || key_wire == NULL) {
        wipe(encrypt_key, sizeof(encrypt_key));
        wipe(nvram, partition->size);
        free(nvram);
        return err == ESP_OK ? ESP_FAIL : err;
    }

    size_t packed_len = 0;
    uint8_t *packed = sparse_pack(nvram, partition->size, &packed_len);
    const uint8_t *payload = nvram;
    size_t payload_len = partition->size;
    const char *codec = NULL;
    if (packed != NULL) {
        payload = packed;
        payload_len = packed_len;
        codec = NVRAM_CODEC_SPARSE;
        unit_log(PU_LOG_INFO, "Packed Zigbee NVRAM %u -> %u bytes",
                 (unsigned)partition->size, (unsigned)packed_len);
        wipe(nvram, partition->size);
        free(nvram);
        nvram = NULL;
    }

    char ext_hex[17];
    char ieee_hex[17];
    static const char alphabet[] = "0123456789abcdef";
    for (size_t index = 0; index < 8; ++index) {
        ext_hex[index * 2] = alphabet[ext_pan[index] >> 4];
        ext_hex[index * 2 + 1] = alphabet[ext_pan[index] & 0x0f];
        ieee_hex[index * 2] = alphabet[ieee[index] >> 4];
        ieee_hex[index * 2 + 1] = alphabet[ieee[index] & 0x0f];
    }
    ext_hex[16] = '\0';
    ieee_hex[16] = '\0';

    char header[384];
    int header_len = snprintf(
        header, sizeof(header),
        "{\"type\":\"network_state\",\"version\":%d,\"updated_ms\":%u,"
        "\"network\":{\"channel\":%u,\"pan_id\":%u,\"extended_pan_id\":\"%s\","
        "\"coordinator_ieee\":\"%s\",\"network_key\":\"%s\"},\"devices\":",
        SNAPSHOT_VERSION, (unsigned)(esp_timer_get_time() / 1000), channel, pan_id,
        ext_hex, ieee_hex, key_wire);
    free(key_wire);
    const size_t devices_len = strlen(devices_json);
    char intro[192];
    if (codec != NULL) {
        snprintf(intro, sizeof(intro),
                 ",\"nvram\":{\"size\":%u,\"packed_size\":%u,\"chunk_bytes\":%u,"
                 "\"codec\":\"%s\",\"parts\":[",
                 (unsigned)partition->size, (unsigned)payload_len, NVRAM_CHUNK_BYTES,
                 codec);
    } else {
        snprintf(intro, sizeof(intro),
                 ",\"nvram\":{\"size\":%u,\"packed_size\":%u,\"chunk_bytes\":%u,"
                 "\"parts\":[",
                 (unsigned)partition->size, (unsigned)payload_len, NVRAM_CHUNK_BYTES);
    }
    if (header_len < 0 || (size_t)header_len >= sizeof(header) ||
        (size_t)header_len + devices_len + strlen(intro) >= SNAPSHOT_PREFIX_MAX) {
        wipe(encrypt_key, sizeof(encrypt_key));
        if (nvram != NULL) {
            wipe(nvram, partition->size);
            free(nvram);
        }
        if (packed != NULL) {
            wipe(packed, packed_len);
            free(packed);
        }
        return ESP_ERR_INVALID_SIZE;
    }

    snapshot_body_t body = {
        .encrypt_key = encrypt_key,
        .header = header,
        .devices_json = devices_json,
        .nvram_intro = intro,
        .packed = payload,
        .packed_len = payload_len,
        .suffix = "]}}",
    };
    size_t inner_bytes = (size_t)header_len + devices_len + strlen(intro) +
                         nvram_parts_json_bytes(payload_len) + strlen(body.suffix);
    err = pu_client_set_state_storage_stream(client, write_snapshot_inner, &body);
    wipe(encrypt_key, sizeof(encrypt_key));
    if (nvram != NULL) {
        wipe(nvram, partition->size);
        free(nvram);
    }
    if (packed != NULL) {
        wipe(packed, packed_len);
        free(packed);
    }
    if (err == ESP_OK) {
        unit_log(PU_LOG_INFO, "Pepeunit storage updated: %u device(s), %u byte state",
                 device_count, (unsigned)inner_bytes);
    } else {
        unit_log(PU_LOG_ERROR,
                 "Pepeunit storage write failed: %s json=%u (free=%u largest=%u)",
                 esp_err_to_name(err), (unsigned)inner_bytes,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    return err;
}
