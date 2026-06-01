#pragma once

#ifndef BLACKOUT_PROTOCOL_H
#define BLACKOUT_PROTOCOL_H

#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t blackout_protocol_init(void);
esp_err_t blackout_protocol_activate(void);
esp_err_t blackout_protocol_abort(void);
bool blackout_protocol_is_active(void);
time_t blackout_protocol_get_end_time(void);

#ifdef __cplusplus
}
#endif

#endif
