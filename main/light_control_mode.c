#include "light_control_mode.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#define LIGHT_MODE_NVS_NAMESPACE "storage"
#define LIGHT_MODE_NVS_KEY "light_mode"

static const char *TAG = "light_mode";
static SemaphoreHandle_t s_lock = NULL;
static light_control_source_t s_source = LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO;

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

static esp_err_t load_source_from_nvs(light_control_source_t *source)
{
    if (source == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(LIGHT_MODE_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t stored_mode = 0;
    err = nvs_get_u8(nvs_handle, LIGHT_MODE_NVS_KEY, &stored_mode);
    nvs_close(nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    if (stored_mode > (uint8_t)LIGHT_CONTROL_SOURCE_SOCKET) {
        return ESP_ERR_INVALID_SIZE;
    }

    *source = (light_control_source_t)stored_mode;
    return ESP_OK;
}

static esp_err_t save_source_to_nvs(light_control_source_t source)
{
    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(LIGHT_MODE_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(nvs_handle, LIGHT_MODE_NVS_KEY, (uint8_t)source);
    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);
    return err;
}

esp_err_t light_control_mode_init(void)
{
    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    light_control_source_t loaded_source = LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO;
    esp_err_t load_err = load_source_from_nvs(&loaded_source);
    if (load_err == ESP_OK) {
        s_source = loaded_source;
        return ESP_OK;
    }

    if (load_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to load light mode from NVS: %s", esp_err_to_name(load_err));
    }

    s_source = LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO;
    esp_err_t save_err = save_source_to_nvs(s_source);
    if (save_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to persist default light mode: %s", esp_err_to_name(save_err));
    }

    return ESP_OK;
}

light_control_source_t light_control_mode_get(void)
{
    light_control_source_t source = LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO;

    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        source = s_source;
        xSemaphoreGive(s_lock);
    }

    return source;
}

bool light_control_mode_is_socket(void)
{
    return light_control_mode_get() == LIGHT_CONTROL_SOURCE_SOCKET;
}

esp_err_t light_control_mode_set(light_control_source_t source)
{
    if (source != LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO && source != LIGHT_CONTROL_SOURCE_SOCKET) {
        return ESP_ERR_INVALID_ARG;
    }

    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    light_control_source_t previous = s_source;
    if (previous == source) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    s_source = source;
    xSemaphoreGive(s_lock);

    esp_err_t save_err = save_source_to_nvs(source);
    if (save_err != ESP_OK) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_source = previous;
            xSemaphoreGive(s_lock);
        }
        return save_err;
    }

    ESP_LOGI(TAG,
             "Light control source changed to %s",
             source == LIGHT_CONTROL_SOURCE_SOCKET ? "socket" : "schedule+gpio");
    return ESP_OK;
}
