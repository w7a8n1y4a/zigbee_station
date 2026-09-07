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
#define SNAPSHOT_PART_MAX 2048
#define SNAPSHOT_KEY_MAX 24
#define SNAPSHOT_UNWRAP_MAX 8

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

static cJSON *unwrap_document(cJSON *root)
{
    while (root != NULL) {
        if (cJSON_IsString(root) && root->valuestring != NULL) {
            cJSON *nested = cJSON_Parse(root->valuestring);
            cJSON_Delete(root);
            root = nested;
            continue;
        }
        if (!cJSON_IsObject(root)) {
            break;
        }
        if (cJSON_GetObjectItemCaseSensitive(root, "network") != NULL ||
            cJSON_GetObjectItemCaseSensitive(root, "devices") != NULL ||
            cJSON_GetObjectItemCaseSensitive(root, "nvram") != NULL) {
            break;
        }
        cJSON *state = cJSON_DetachItemFromObjectCaseSensitive(root, "state");
        cJSON_Delete(root);
        root = state;
    }
    return cJSON_IsObject(root) ? root : NULL;
}

static bool put_le16(uint8_t *dst, size_t cap, size_t *offset, uint16_t value)
{
    if (*offset + 2 > cap) {
        return false;
    }
    dst[(*offset)++] = (uint8_t)(value & 0xff);
    dst[(*offset)++] = (uint8_t)(value >> 8);
    return true;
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

static uint8_t *sparse_pack(const uint8_t *src, size_t size, size_t *out_len)
{
    size_t cap = size + size / 2U + 32U;
    uint8_t *dst = malloc(cap);
    if (dst == NULL) {
        return NULL;
    }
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
            if (start > 0xffffU ||
                !put_le16(dst, cap, &out, (uint16_t)start) ||
                !put_le16(dst, cap, &out, chunk) || out + chunk > cap) {
                free(dst);
                return NULL;
            }
            memcpy(dst + out, src + start, chunk);
            out += chunk;
            start += chunk;
            length -= chunk;
        }
    }
    *out_len = out;
    return dst;
}

static bool sparse_unpack(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len)
{
    memset(dst, 0xff, dst_len);
    size_t offset = 0;
    while (offset < src_len) {
        uint16_t start = 0;
        uint16_t length = 0;
        if (!get_le16(src, src_len, &offset, &start) ||
            !get_le16(src, src_len, &offset, &length) ||
            (size_t)start + length > dst_len || offset + length > src_len) {
            return false;
        }
        memcpy(dst + start, src + offset, length);
        offset += length;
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
        size_json->valuedouble != (double)partition->size || chunk_json->valueint <= 0 ||
        (size_t)chunk_json->valueint > NVRAM_CHUNK_BYTES) {
        return false;
    }
    *nvram_size = (size_t)size_json->valuedouble;
    *chunk_bytes = (size_t)chunk_json->valueint;
    *packed_size = *sparse && cJSON_IsNumber(packed_json) ? (size_t)packed_json->valuedouble
                                                          : *nvram_size;
    return *packed_size <= *nvram_size;
}

static bool decode_cipher_parts(pu_client_t *client, const cJSON *parts, uint8_t *buffer,
                                size_t total)
{
    char encrypt_key[ENCRYPT_KEY_MAX] = {0};
    if (read_encrypt_key(client, encrypt_key, sizeof(encrypt_key)) != ESP_OK) {
        return false;
    }
    int part_count = cJSON_GetArraySize(parts);
    size_t offset = 0;
    bool ok = true;
    for (int index = 0; ok && index < part_count && offset < total; ++index) {
        cJSON *part = cJSON_GetArrayItem(parts, index);
        uint8_t *plain = NULL;
        size_t plain_length = 0;
        if (!cJSON_IsString(part) ||
            pu_crypto_aes_gcm_decode(encrypt_key, part->valuestring, &plain, &plain_length) !=
                ESP_OK ||
            plain == NULL || plain_length == 0 || offset + plain_length > total) {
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
    if (part_count < 0 || (size_t)part_count < needed_parts) {
        return false;
    }
    if (packed_size == 0) {
        if (!sparse) {
            return false;
        }
        uint8_t *raw = malloc(nvram_size);
        if (raw == NULL) {
            return false;
        }
        memset(raw, 0xff, nvram_size);
        *data = raw;
        *size = nvram_size;
        return true;
    }

    uint8_t *packed = malloc(packed_size);
    if (packed == NULL) {
        return false;
    }
    if (!decode_cipher_parts(client, parts, packed, packed_size)) {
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

typedef struct {
    pu_client_t *client;
    char prefix[SNAPSHOT_PREFIX_MAX];
    size_t prefix_len;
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
    int brace_depth;
    int unwrap_layers;
    bool unwrap_esc[SNAPSHOT_UNWRAP_MAX];
    bool in_string;
    bool str_escape;
    bool collecting_key;
    bool maybe_key;
    bool after_state_colon;
    bool begun;
    bool saw_nvram;
    bool nested_wrap;
    bool in_parts;
    bool parts_array_open;
    bool in_part_string;
    bool part_escape;
    bool parts_done;
    bool sparse;
    bool have_encrypt;
    bool overflow;
    bool failed;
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

    char close[16];
    size_t n = 0;
    if (p->in_parts) {
        close[n++] = '[';
        close[n++] = ']';
    }
    while (braces > 0 && n + 1 < sizeof(close)) {
        close[n++] = '}';
        --braces;
    }
    close[n] = '\0';

    size_t total = p->prefix_len + n;
    char *text = malloc(total + 1U);
    if (text == NULL) {
        return NULL;
    }
    memcpy(text, p->prefix, p->prefix_len);
    memcpy(text + p->prefix_len, close, n);
    text[total] = '\0';
    cJSON *root = unwrap_document(cJSON_ParseWithLength(text, total));
    free(text);
    return root;
}

static bool begin_parts(snapshot_pull_t *p)
{
    p->in_parts = true;
    cJSON *root = parse_closed_prefix(p);
    if (root == NULL) {
        return false;
    }
    cJSON *devices = cJSON_DetachItemFromObjectCaseSensitive(root, "devices");
    p->devices = cJSON_IsArray(devices) ? devices : NULL;
    if (!cJSON_IsArray(devices)) {
        cJSON_Delete(devices);
    }
    cJSON *nvram = cJSON_GetObjectItemCaseSensitive(root, "nvram");
    bool ok = load_nvram_meta(nvram, &p->nvram_size, &p->packed_size, &p->chunk_bytes, &p->sparse);
    cJSON_Delete(root);
    if (!ok) {
        return false;
    }
    if (p->packed_size == 0) {
        return p->sparse;
    }
    p->packed = malloc(p->packed_size);
    if (p->packed == NULL) {
        return false;
    }
    if (read_encrypt_key(p->client, p->encrypt_key, sizeof(p->encrypt_key)) != ESP_OK) {
        return false;
    }
    p->have_encrypt = true;
    return true;
}

static bool accept_part(snapshot_pull_t *p)
{
    if (p->packed_size == 0) {
        return p->part_len == 0;
    }
    if (!p->have_encrypt || p->packed == NULL) {
        return false;
    }
    uint8_t *plain = NULL;
    size_t plain_length = 0;
    if (pu_crypto_aes_gcm_decode(p->encrypt_key, p->part, &plain, &plain_length) != ESP_OK) {
        return false;
    }
    bool ok = plain != NULL && plain_length > 0 && p->packed_off + plain_length <= p->packed_size &&
              plain_length <= p->chunk_bytes;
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
    p->failed = true;
    if (overflow) {
        p->overflow = true;
    }
}

static void reset_snapshot_document(snapshot_pull_t *p)
{
    p->prefix_len = 0;
    p->brace_depth = 0;
    p->in_string = false;
    p->str_escape = false;
    p->collecting_key = false;
    p->maybe_key = false;
    p->saw_nvram = false;
    p->key_len = 0;
    p->key[0] = '\0';
}

static char decode_json_escape(char c)
{
    if (c == 'n') {
        return '\n';
    }
    if (c == 'r') {
        return '\r';
    }
    if (c == 't') {
        return '\t';
    }
    if (c == 'b') {
        return '\b';
    }
    if (c == 'f') {
        return '\f';
    }
    return c;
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
    return true;
}

static void feed_json_byte(snapshot_pull_t *p, char c)
{
    if (p->failed) {
        return;
    }

    if (p->in_parts) {
        if (p->parts_done) {
            return;
        }
        if (!p->in_part_string) {
            if (is_json_ws(c) || c == ',') {
                return;
            }
            if (c == '[') {
                p->parts_array_open = true;
                return;
            }
            if (c == ']') {
                p->parts_done = true;
                return;
            }
            if (c == '"' && p->parts_array_open) {
                p->in_part_string = true;
                p->part_escape = false;
                p->part_len = 0;
                p->part[0] = '\0';
                return;
            }
            fail_pull(p, false);
            return;
        }
        if (p->part_escape) {
            if (p->part_len + 1U >= sizeof(p->part)) {
                fail_pull(p, true);
                return;
            }
            p->part[p->part_len++] = c;
            p->part_escape = false;
            return;
        }
        if (c == '\\') {
            p->part_escape = true;
            return;
        }
        if (c == '"') {
            p->part[p->part_len] = '\0';
            p->in_part_string = false;
            if (!accept_part(p)) {
                fail_pull(p, false);
            }
            return;
        }
        if (p->part_len + 1U >= sizeof(p->part)) {
            fail_pull(p, true);
            return;
        }
        p->part[p->part_len++] = c;
        return;
    }

    if (p->prefix_len + 1U >= sizeof(p->prefix)) {
        unit_log(PU_LOG_ERROR, "Snapshot header exceeded %u bytes before nvram parts",
                 (unsigned)sizeof(p->prefix));
        fail_pull(p, true);
        return;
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
    } else if (c == '}') {
        --p->brace_depth;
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
    if (strcmp(p->key, "state") == 0) {
        p->after_state_colon = true;
    } else if (strcmp(p->key, "nvram") == 0) {
        p->saw_nvram = true;
    } else if (p->saw_nvram && strcmp(p->key, "parts") == 0 && !begin_parts(p)) {
        fail_pull(p, p->packed == NULL && p->packed_size > 0);
    }
}

static void feed_wire_byte(snapshot_pull_t *p, char c)
{
    if (p->failed) {
        return;
    }

    int layer = 0;
    while (layer < p->unwrap_layers) {
        if (p->unwrap_esc[layer]) {
            p->unwrap_esc[layer] = false;
            c = decode_json_escape(c);
            layer++;
            continue;
        }
        if (c == '\\') {
            p->unwrap_esc[layer] = true;
            return;
        }
        if (c == '"') {
            p->unwrap_layers = layer;
            memset(p->unwrap_esc, 0, sizeof(p->unwrap_esc));
            return;
        }
        layer++;
    }

    if (p->after_state_colon) {
        if (is_json_ws(c)) {
            return;
        }
        p->after_state_colon = false;
        if (c == '"') {
            if (!push_state_string_wrap(p)) {
                fail_pull(p, false);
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
    const char *bytes = data;
    for (size_t index = 0; index < length; ++index) {
        feed_wire_byte(p, bytes[index]);
        if (p->failed) {
            return p->overflow ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_RESPONSE;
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
    if (p->packed != NULL) {
        wipe(p->packed, p->packed_size);
        free(p->packed);
    }
    wipe(p->encrypt_key, sizeof(p->encrypt_key));
    wipe(p->part, p->part_len);
    free(p);
}

static void apply_decoded_nvram(zigbee_snapshot_t *snapshot, cJSON *devices, uint8_t *nvram,
                                size_t nvram_size, bool have_nvram)
{
    snapshot->devices = cJSON_IsArray(devices) ? devices : NULL;
    if (!cJSON_IsArray(devices)) {
        cJSON_Delete(devices);
    }
    snapshot->nvram = nvram;
    snapshot->nvram_size = nvram_size;
    snapshot->usable = have_nvram;
    snapshot->empty = !have_nvram &&
                      (snapshot->devices == NULL || cJSON_GetArraySize(snapshot->devices) == 0);
}

static void log_snapshot_result(const zigbee_snapshot_t *snapshot)
{
    if (snapshot->usable) {
        unit_log(PU_LOG_INFO, "Pepeunit storage has Zigbee NVRAM (%u bytes, %d device(s))",
                 (unsigned)snapshot->nvram_size,
                 snapshot->devices != NULL ? cJSON_GetArraySize(snapshot->devices) : 0);
    } else if (!snapshot->empty) {
        unit_log(PU_LOG_WARNING,
                 "Pepeunit storage has a roster but no usable NVRAM; a new radio network will be formed");
    } else {
        unit_log(PU_LOG_INFO, "Pepeunit storage has no Zigbee snapshot");
    }
}

static bool finish_streamed_nvram(snapshot_pull_t *p, uint8_t **nvram, size_t *nvram_size)
{
    if (p->in_part_string || !p->parts_done || p->packed_off != p->packed_size) {
        return false;
    }
    if (p->packed_size == 0) {
        uint8_t *raw = malloc(p->nvram_size);
        if (raw == NULL) {
            return false;
        }
        memset(raw, 0xff, p->nvram_size);
        *nvram = raw;
        *nvram_size = p->nvram_size;
        return true;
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
    pu_client_t *client;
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
    char encrypt_key[ENCRYPT_KEY_MAX] = {0};
    if (read_encrypt_key(body->client, encrypt_key, sizeof(encrypt_key)) != ESP_OK) {
        return ESP_FAIL;
    }
    bool first = true;
    esp_err_t err = ESP_OK;
    for (size_t offset = 0; err == ESP_OK && offset < body->packed_len;
         offset += NVRAM_CHUNK_BYTES) {
        size_t chunk = body->packed_len - offset;
        if (chunk > NVRAM_CHUNK_BYTES) {
            chunk = NVRAM_CHUNK_BYTES;
        }
        char *wire = NULL;
        err = pu_crypto_aes_gcm_encode(encrypt_key, body->packed + offset, chunk, &wire);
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
    wipe(encrypt_key, sizeof(encrypt_key));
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
    snapshot->empty = true;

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
    if (p->failed) {
        err = p->overflow ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_RESPONSE;
        snapshot_pull_release(p);
        return err;
    }
    if (p->nested_wrap) {
        unit_log(PU_LOG_WARNING,
                 "Pepeunit storage had nested state wrappers; a single snapshot will replace it");
    }

    if (p->in_parts) {
        uint8_t *nvram = NULL;
        size_t nvram_size = 0;
        bool have_nvram = finish_streamed_nvram(p, &nvram, &nvram_size);
        if (p->in_part_string || !p->parts_done) {
            snapshot_pull_release(p);
            if (nvram != NULL) {
                wipe(nvram, nvram_size);
                free(nvram);
            }
            return ESP_ERR_INVALID_RESPONSE;
        }
        apply_decoded_nvram(snapshot, p->devices, nvram, nvram_size, have_nvram);
        p->devices = NULL;
        log_snapshot_result(snapshot);
        snapshot_pull_release(p);
        return ESP_OK;
    }

    if (p->prefix_len == 0) {
        unit_log(PU_LOG_INFO, "Pepeunit storage is empty");
        snapshot_pull_release(p);
        return ESP_OK;
    }

    cJSON *root = unwrap_document(cJSON_ParseWithLength(p->prefix, p->prefix_len));
    snapshot_pull_release(p);
    if (root == NULL) {
        unit_log(PU_LOG_INFO, "Pepeunit storage is empty");
        return ESP_OK;
    }

    cJSON *devices = cJSON_DetachItemFromObjectCaseSensitive(root, "devices");
    cJSON *nvram = cJSON_GetObjectItemCaseSensitive(root, "nvram");
    uint8_t *nvram_data = NULL;
    size_t nvram_size = 0;
    bool have_nvram = cJSON_IsObject(nvram) &&
                      decode_nvram_object(client, nvram, &nvram_data, &nvram_size);
    cJSON_Delete(root);
    apply_decoded_nvram(snapshot, devices, nvram_data, nvram_size, have_nvram);
    log_snapshot_result(snapshot);
    return ESP_OK;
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
    esp_err_t err = esp_partition_erase_range(partition, 0, partition->size);
    if (err == ESP_OK) {
        err = esp_partition_write(partition, 0, snapshot->nvram, snapshot->nvram_size);
    }
    if (err == ESP_OK) {
        unit_log(PU_LOG_INFO, "Installed Zigbee NVRAM from Pepeunit storage");
    } else {
        unit_log(PU_LOG_ERROR, "Failed to install Zigbee NVRAM: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t zigbee_snapshot_push(pu_client_t *client, const cJSON *devices)
{
    if (client == NULL || !cJSON_IsArray(devices)) {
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

    char encrypt_key[ENCRYPT_KEY_MAX] = {0};
    char *key_wire = NULL;
    esp_err_t err = read_encrypt_key(client, encrypt_key, sizeof(encrypt_key));
    if (err == ESP_OK) {
        err = pu_crypto_aes_gcm_encode(encrypt_key, network_key, NETWORK_KEY_BYTES, &key_wire);
    }
    wipe(encrypt_key, sizeof(encrypt_key));
    wipe(network_key, sizeof(network_key));
    if (err != ESP_OK || key_wire == NULL) {
        wipe(nvram, partition->size);
        free(nvram);
        return err == ESP_OK ? ESP_FAIL : err;
    }

    size_t packed_len = 0;
    uint8_t *packed = sparse_pack(nvram, partition->size, &packed_len);
    const uint8_t *payload = nvram;
    size_t payload_len = partition->size;
    const char *codec = NULL;
    if (packed != NULL && packed_len < partition->size) {
        payload = packed;
        payload_len = packed_len;
        codec = NVRAM_CODEC_SPARSE;
        unit_log(PU_LOG_INFO, "Packed Zigbee NVRAM %u -> %u bytes",
                 (unsigned)partition->size, (unsigned)packed_len);
        wipe(nvram, partition->size);
        free(nvram);
        nvram = NULL;
    } else if (packed != NULL) {
        wipe(packed, packed_len);
        free(packed);
        packed = NULL;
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
    char *devices_json = cJSON_PrintUnformatted(devices);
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
    if (header_len < 0 || (size_t)header_len >= sizeof(header) || devices_json == NULL) {
        if (nvram != NULL) {
            wipe(nvram, partition->size);
            free(nvram);
        }
        if (packed != NULL) {
            wipe(packed, packed_len);
            free(packed);
        }
        free(devices_json);
        return ESP_ERR_NO_MEM;
    }

    snapshot_body_t body = {
        .client = client,
        .header = header,
        .devices_json = devices_json,
        .nvram_intro = intro,
        .packed = payload,
        .packed_len = payload_len,
        .suffix = "]}}",
    };
    size_t inner_bytes = (size_t)header_len + strlen(devices_json) + strlen(intro) +
                         nvram_parts_json_bytes(payload_len) + strlen(body.suffix);
    err = pu_client_set_state_storage_stream(client, write_snapshot_inner, &body);
    if (nvram != NULL) {
        wipe(nvram, partition->size);
        free(nvram);
    }
    if (packed != NULL) {
        wipe(packed, packed_len);
        free(packed);
    }
    free(devices_json);
    if (err == ESP_OK) {
        unit_log(PU_LOG_INFO, "Pepeunit storage updated: %d device(s), %u byte state",
                 cJSON_GetArraySize(devices), (unsigned)inner_bytes);
    } else {
        unit_log(PU_LOG_ERROR,
                 "Pepeunit storage write failed: %s json=%u (free=%u largest=%u)",
                 esp_err_to_name(err), (unsigned)inner_bytes,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    return err;
}
