// ...existing code...
#pragma once

#ifndef IO_MANAGER_H
#define IO_MANAGER_H

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>

#include "aquarium_board_pins.h"

#define MAX_FAN_INTENSITY 1000  // Max fan speed 
#define DEFAULT_MINIMUM_FAN_INTENSITY 50  // Default minimum fan speed to keep it running
#define MINIMUM_FAN_INTENSITY DEFAULT_MINIMUM_FAN_INTENSITY
#define MINIMUM_FAN_INTENSITY_MIN 1
#define MINIMUM_FAN_INTENSITY_MAX (MAX_FAN_INTENSITY - 1)

#define LIGHT_CONTROL_GPIO ((gpio_num_t)AQUARIUM_GPIO_LIGHT_CONTROL)
#define HEAT_CONTROL_GPIO ((gpio_num_t)AQUARIUM_GPIO_HEAT_CONTROL)
#define CO2_CONTROL_GPIO ((gpio_num_t)AQUARIUM_GPIO_CO2)
#define FILTER_CONTROL_GPIO ((gpio_num_t)AQUARIUM_GPIO_FILTER)
#define PUMP_CONTROL_GPIO ((gpio_num_t)AQUARIUM_GPIO_PUMP)
#define WATER_LEVEL_SENSOR_GPIO ((gpio_num_t)AQUARIUM_GPIO_WATER_LEVEL)
#define BUTTON_GPIO ((gpio_num_t)AQUARIUM_GPIO_BUTTON)
#define SW_1_GPIO ((gpio_num_t)AQUARIUM_GPIO_SW_1)
#define SW_2_GPIO ((gpio_num_t)AQUARIUM_GPIO_SW_2)
#define SW_3_GPIO ((gpio_num_t)AQUARIUM_GPIO_SW_3)
#define SW_4_GPIO ((gpio_num_t)AQUARIUM_GPIO_SW_4)
#define FAN_GPIO_NUM ((gpio_num_t)AQUARIUM_GPIO_FAN)
#define FILTER_BUTTON_OFF_SECONDS 20
#define LED_TASK_TICK_MS 100         // Task tick interval in milliseconds

/* Water level input defaults assume a float switch with pull-up enabled:
 * GPIO HIGH = low water level, GPIO LOW = normal/high water level. */
#ifndef AQUARIUM_WATER_LEVEL_LOW_GPIO_LEVEL
#define AQUARIUM_WATER_LEVEL_LOW_GPIO_LEVEL 1
#endif

/* Pump relay polarity can differ from other relays.
 * 1 = GPIO high turns pump ON (active-high), 0 = active-low. */
#ifndef AQUARIUM_PUMP_ACTIVE_LEVEL
#define AQUARIUM_PUMP_ACTIVE_LEVEL 1
#endif

/* Output relay polarity configuration.
 * 1 = GPIO high turns output ON (active-high), 0 = active-low. */
#ifndef AQUARIUM_LIGHT_ACTIVE_LEVEL
#define AQUARIUM_LIGHT_ACTIVE_LEVEL 1
#endif

#ifndef AQUARIUM_HEAT_ACTIVE_LEVEL
#define AQUARIUM_HEAT_ACTIVE_LEVEL 1
#endif

#ifndef AQUARIUM_CO2_ACTIVE_LEVEL
#define AQUARIUM_CO2_ACTIVE_LEVEL 1
#endif

#ifndef AQUARIUM_FILTER_ACTIVE_LEVEL
#define AQUARIUM_FILTER_ACTIVE_LEVEL 1
#endif

#if AQUARIUM_LIGHT_ACTIVE_LEVEL
#define LIGHT_GPIO_LEVEL_ON 1
#define LIGHT_GPIO_LEVEL_OFF 0
#else
#define LIGHT_GPIO_LEVEL_ON 0
#define LIGHT_GPIO_LEVEL_OFF 1
#endif

#if AQUARIUM_HEAT_ACTIVE_LEVEL
#define HEAT_GPIO_LEVEL_ON 1
#define HEAT_GPIO_LEVEL_OFF 0
#else
#define HEAT_GPIO_LEVEL_ON 0
#define HEAT_GPIO_LEVEL_OFF 1
#endif

#if AQUARIUM_CO2_ACTIVE_LEVEL
#define CO2_GPIO_LEVEL_ON 1
#define CO2_GPIO_LEVEL_OFF 0
#else
#define CO2_GPIO_LEVEL_ON 0
#define CO2_GPIO_LEVEL_OFF 1
#endif

#if AQUARIUM_FILTER_ACTIVE_LEVEL
#define FILTER_GPIO_LEVEL_ON 1
#define FILTER_GPIO_LEVEL_OFF 0
#else
#define FILTER_GPIO_LEVEL_ON 0
#define FILTER_GPIO_LEVEL_OFF 1
#endif

#if AQUARIUM_PUMP_ACTIVE_LEVEL
#define PUMP_GPIO_LEVEL_ON 1
#define PUMP_GPIO_LEVEL_OFF 0
#else
#define PUMP_GPIO_LEVEL_ON 0
#define PUMP_GPIO_LEVEL_OFF 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	IO_BUTTON_SW_1 = 0,
	IO_BUTTON_SW_2,
	IO_BUTTON_SW_3,
	IO_BUTTON_SW_4,
	IO_BUTTON_COUNT
} io_button_id_t;

typedef enum {
	IO_WATER_LEVEL_UNKNOWN = 0,
	IO_WATER_LEVEL_LOW,
	IO_WATER_LEVEL_HIGH,
} io_water_level_state_t;

void fan_speed_increase(void);
void fan_stop(void);
esp_err_t io_manager_task_init();
bool is_fan_on(void);
uint16_t get_fan_intensity(void);
uint16_t io_get_minimum_fan_intensity(void);
esp_err_t io_set_minimum_fan_intensity(uint16_t intensity);

void light_control(bool on);
bool is_light_on(void);
void heat_control(bool on);
bool is_heater_on(void);
void co2_control(bool on);
bool is_co2_on(void);
void filter_control(bool on);
bool is_filter_on(void);
void pump_control(bool on);
bool is_pump_on(void);
esp_err_t pump_run_for_seconds(uint32_t seconds);
void io_set_auto_top_off_stop_enabled(bool enabled);
bool io_is_auto_top_off_stop_enabled(void);
void filter_pause_init(void);
bool io_button_is_pressed(io_button_id_t button_id);
uint8_t io_buttons_get_state_mask(void);
io_water_level_state_t io_get_water_level_state(void);
bool io_is_water_level_normal(void);
const char *io_get_water_level_label(void);

#endif // IO_MANAGER_H
#ifdef __cplusplus
}
#endif
// ...existing code...