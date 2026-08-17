#include "unit_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UNIT_LOG_PENDING_MAX 16

typedef struct {
    pu_log_level_t level;
    char *text;
} pending_log_t;

static pu_client_t *s_client;
static pending_log_t s_pending[UNIT_LOG_PENDING_MAX];
static size_t s_pending_count;

static char *format_message(const char *format, va_list arguments)
{
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (length < 0) {
        return NULL;
    }
    char *text = malloc((size_t)length + 1);
    if (text == NULL) {
        return NULL;
    }
    vsnprintf(text, (size_t)length + 1, format, arguments);
    return text;
}

static void enqueue_pending(pu_log_level_t level, char *text)
{
    if (text == NULL) {
        return;
    }
    if (s_pending_count >= UNIT_LOG_PENDING_MAX) {
        free(s_pending[0].text);
        memmove(&s_pending[0], &s_pending[1],
                (UNIT_LOG_PENDING_MAX - 1) * sizeof(s_pending[0]));
        s_pending_count = UNIT_LOG_PENDING_MAX - 1;
    }
    s_pending[s_pending_count].level = level;
    s_pending[s_pending_count].text = text;
    ++s_pending_count;
}

void unit_log_bind(pu_client_t *client)
{
    s_client = client;
    if (client == NULL) {
        return;
    }
    for (size_t index = 0; index < s_pending_count; ++index) {
        pu_client_log(client, s_pending[index].level, "%s", s_pending[index].text);
        free(s_pending[index].text);
        s_pending[index].text = NULL;
    }
    s_pending_count = 0;
}

void unit_log(pu_log_level_t level, const char *format, ...)
{
    if (format == NULL) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    if (s_client != NULL) {
        char *text = format_message(format, arguments);
        va_end(arguments);
        if (text != NULL) {
            pu_client_log(s_client, level, "%s", text);
            free(text);
        }
        return;
    }
    enqueue_pending(level, format_message(format, arguments));
    va_end(arguments);
}
