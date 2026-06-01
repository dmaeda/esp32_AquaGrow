#include "sensor_roles.h"

#include <stdbool.h>
#include <stdint.h>
#include <math.h>

#include "esp_ds18b20.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "sensor_roles";

#define SENSOR_ROLES_MAX_INDEX 7
#define SENSOR_ROLES_NVS_NAMESPACE "storage"
#define SENSOR_ROLES_NVS_KEY_AQUARIUM "sensor_aqu"
#define SENSOR_ROLES_NVS_KEY_AMBIENT "sensor_amb"

static SemaphoreHandle_t s_lock = NULL;
static int s_aquarium_sensor_index = SENSOR_ROLES_DEFAULT_AQUARIUM_INDEX;
static int s_ambient_sensor_index = SENSOR_ROLES_DEFAULT_AMBIENT_INDEX;

static bool is_valid_ds18b20_temperature(float value)
{
    return isfinite(value) && value >= -55.0f && value <= 125.0f;
}

static bool is_valid_sensor_index(int index)
{
    return index >= 0 && index <= SENSOR_ROLES_MAX_INDEX;
}

static void ensure_lock(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static esp_err_t ensure_nvs_ready(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            return err;
        }
        err = nvs_flash_init();
    }

    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }

    return err;
}

static esp_err_t load_from_nvs(int *aquarium_sensor_index, int *ambient_sensor_index)
{
    if (aquarium_sensor_index == NULL || ambient_sensor_index == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(SENSOR_ROLES_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t stored_aquarium_index = 0;
    uint8_t stored_ambient_index = 0;
    esp_err_t aquarium_err = nvs_get_u8(nvs_handle, SENSOR_ROLES_NVS_KEY_AQUARIUM, &stored_aquarium_index);
    esp_err_t ambient_err = nvs_get_u8(nvs_handle, SENSOR_ROLES_NVS_KEY_AMBIENT, &stored_ambient_index);
    nvs_close(nvs_handle);

    if (aquarium_err != ESP_OK || ambient_err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    if (!is_valid_sensor_index((int)stored_aquarium_index) ||
        !is_valid_sensor_index((int)stored_ambient_index)) {
        return ESP_ERR_INVALID_STATE;
    }

    *aquarium_sensor_index = (int)stored_aquarium_index;
    *ambient_sensor_index = (int)stored_ambient_index;
    return ESP_OK;
}

static esp_err_t save_to_nvs(int aquarium_sensor_index, int ambient_sensor_index)
{
    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(SENSOR_ROLES_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(nvs_handle, SENSOR_ROLES_NVS_KEY_AQUARIUM, (uint8_t)aquarium_sensor_index);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs_handle, SENSOR_ROLES_NVS_KEY_AMBIENT, (uint8_t)ambient_sensor_index);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);
    return err;
}

esp_err_t sensor_roles_init(void)
{
    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int loaded_aquarium_index = SENSOR_ROLES_DEFAULT_AQUARIUM_INDEX;
    int loaded_ambient_index = SENSOR_ROLES_DEFAULT_AMBIENT_INDEX;
    esp_err_t load_err = load_from_nvs(&loaded_aquarium_index, &loaded_ambient_index);
    if (load_err != ESP_OK) {
        loaded_aquarium_index = SENSOR_ROLES_DEFAULT_AQUARIUM_INDEX;
        loaded_ambient_index = SENSOR_ROLES_DEFAULT_AMBIENT_INDEX;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    s_aquarium_sensor_index = loaded_aquarium_index;
    s_ambient_sensor_index = loaded_ambient_index;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG,
             "Sensor roles: aquarium=%d ambient=%d",
             s_aquarium_sensor_index,
             s_ambient_sensor_index);

    return ESP_OK;
}

int sensor_roles_get_aquarium_sensor_index(void)
{
    int index = SENSOR_ROLES_DEFAULT_AQUARIUM_INDEX;
    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        index = s_aquarium_sensor_index;
        xSemaphoreGive(s_lock);
    }
    return index;
}

int sensor_roles_get_ambient_sensor_index(void)
{
    int index = SENSOR_ROLES_DEFAULT_AMBIENT_INDEX;
    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        index = s_ambient_sensor_index;
        xSemaphoreGive(s_lock);
    }
    return index;
}

esp_err_t sensor_roles_set_indices(int aquarium_sensor_index, int ambient_sensor_index)
{
    if (!is_valid_sensor_index(aquarium_sensor_index) ||
        !is_valid_sensor_index(ambient_sensor_index)) {
        return ESP_ERR_INVALID_ARG;
    }

    const int device_count = esp_ds18b20_get_device_count();
    if (device_count > 0 &&
        (aquarium_sensor_index >= device_count || ambient_sensor_index >= device_count)) {
        return ESP_ERR_INVALID_ARG;
    }

    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }

    const int previous_aquarium_index = s_aquarium_sensor_index;
    const int previous_ambient_index = s_ambient_sensor_index;
    s_aquarium_sensor_index = aquarium_sensor_index;
    s_ambient_sensor_index = ambient_sensor_index;
    xSemaphoreGive(s_lock);

    esp_err_t save_err = save_to_nvs(aquarium_sensor_index, ambient_sensor_index);
    if (save_err != ESP_OK) {
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_aquarium_sensor_index = previous_aquarium_index;
            s_ambient_sensor_index = previous_ambient_index;
            xSemaphoreGive(s_lock);
        }
        return save_err;
    }

    ESP_LOGI(TAG,
             "Updated sensor roles: aquarium=%d ambient=%d",
             aquarium_sensor_index,
             ambient_sensor_index);

    return ESP_OK;
}

float sensor_roles_read_aquarium_temperature(void)
{
    const float aquarium_temperature =
        esp_ds18b20_get_readings(sensor_roles_get_aquarium_sensor_index());
    if (is_valid_ds18b20_temperature(aquarium_temperature)) {
        return aquarium_temperature;
    }

    return -100.0f;
}

float sensor_roles_read_ambient_temperature(void)
{
    const float ambient_temperature =
        esp_ds18b20_get_readings(sensor_roles_get_ambient_sensor_index());
    if (is_valid_ds18b20_temperature(ambient_temperature)) {
        return ambient_temperature;
    }

    return sensor_roles_read_aquarium_temperature();
}
