#pragma once

#ifndef LIGHT_CONTROL_MODE_H
#define LIGHT_CONTROL_MODE_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO = 0,
    LIGHT_CONTROL_SOURCE_SOCKET = 1,
} light_control_source_t;

esp_err_t light_control_mode_init(void);
light_control_source_t light_control_mode_get(void);
bool light_control_mode_is_socket(void);
esp_err_t light_control_mode_set(light_control_source_t source);

#ifdef __cplusplus
}
#endif

#endif
