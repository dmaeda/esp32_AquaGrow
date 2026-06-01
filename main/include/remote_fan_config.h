#pragma once

#ifndef REMOTE_FAN_CONFIG_H
#define REMOTE_FAN_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REMOTE_FAN_DEFAULT_PORT 9090

typedef struct {
    bool enabled;
    char host[64];
    uint16_t port;
} remote_fan_config_t;

esp_err_t remote_fan_config_get(remote_fan_config_t *cfg);
esp_err_t remote_fan_config_set(const remote_fan_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif
