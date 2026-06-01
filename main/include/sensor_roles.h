#pragma once

#ifndef SENSOR_ROLES_H
#define SENSOR_ROLES_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SENSOR_ROLES_DEFAULT_AQUARIUM_INDEX 0
#define SENSOR_ROLES_DEFAULT_AMBIENT_INDEX 1

esp_err_t sensor_roles_init(void);
int sensor_roles_get_aquarium_sensor_index(void);
int sensor_roles_get_ambient_sensor_index(void);
esp_err_t sensor_roles_set_indices(int aquarium_sensor_index, int ambient_sensor_index);

float sensor_roles_read_aquarium_temperature(void);
float sensor_roles_read_ambient_temperature(void);

#ifdef __cplusplus
}
#endif

#endif // SENSOR_ROLES_H
