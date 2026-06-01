#pragma once

#ifndef AQUARIUM_LOG_H
#define AQUARIUM_LOG_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AQUARIUM_LOG_DEFAULT_INTERVAL_SECONDS 300U
#define AQUARIUM_LOG_MIN_INTERVAL_SECONDS 10U
#define AQUARIUM_LOG_MAX_INTERVAL_SECONDS 86400U

#define AQUARIUM_LOG_DEFAULT_AQUARIUM_ID 1U
#define AQUARIUM_LOG_MIN_AQUARIUM_ID 1U
#define AQUARIUM_LOG_MAX_AQUARIUM_ID 9999U

esp_err_t aquarium_log_init(void);
esp_err_t aquarium_log_start(void);
uint32_t aquarium_log_get_interval_seconds(void);
esp_err_t aquarium_log_set_interval_seconds(uint32_t interval_seconds);
uint32_t aquarium_log_get_aquarium_id(void);
esp_err_t aquarium_log_set_aquarium_id(uint32_t aquarium_id);

#ifdef __cplusplus
}
#endif

#endif