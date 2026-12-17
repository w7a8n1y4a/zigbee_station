#include "unit_log.h"

#include <stdarg.h>
#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

static pu_client_t *station_client;

void unit_log_bind(pu_client_t *client)
{
    station_client = client;
}

void unit_log_heap(void)
{
    multi_heap_info_t heap;
    heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unit_log(PU_LOG_INFO, "Internal heap: free=%u largest=%u minimum=%u bytes",
             (unsigned)heap.total_free_bytes, (unsigned)heap.largest_free_block,
             (unsigned)heap.minimum_free_bytes);
}

void unit_log(pu_log_level_t level, const char *format, ...)
{
    if (format == NULL || level < PU_LOG_DEBUG || level > PU_LOG_CRITICAL) {
        return;
    }
    char text[384];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (length < 0) {
        return;
    }

    if (station_client != NULL) {
        pu_client_log(station_client, level, "zigbee: %s", text);
    } else if (level >= PU_LOG_INFO) {
        static const char *const level_names[] = {
            "DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL",
        };
        printf("%lld ms %s zigbee: %s\n", (long long)(esp_timer_get_time() / 1000),
               level_names[level], text);
    }
}
