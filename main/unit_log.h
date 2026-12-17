#pragma once

#include "pu_client.h"

void unit_log_bind(pu_client_t *client);
void unit_log(pu_log_level_t level, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
void unit_log_heap(void);
