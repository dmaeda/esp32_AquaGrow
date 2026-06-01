#include "blackout_protocol.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timesync_scheduler.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "io_manager.h"

#define BLACKOUT_NVS_NAMESPACE "storage"
#define BLACKOUT_NVS_KEY "blackout_end"
#define BLACKOUT_DURATION_SECONDS (96 * 60 * 60)
#define BLACKOUT_MONITOR_PERIOD_MS 30000
/* Consider wall-clock synchronized when year reaches this threshold. */
#define BLACKOUT_MIN_VALID_YEAR 2024

static const char *TAG = "blackout_protocol";

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_monitor_task_handle = NULL;
static bool s_active = false;
static time_t s_end_time = 0;

static bool is_wall_clock_valid(const struct tm *local_time)
{
    if (local_time == NULL) {
        return false;
    }

    return (local_time->tm_year + 1900) >= BLACKOUT_MIN_VALID_YEAR;
}

static bool get_current_local_time(time_t *now, struct tm *local_time)
{
    if (now == NULL || local_time == NULL) {
        return false;
    }

    time(now);
    localtime_r(now, local_time);
    return is_wall_clock_valid(local_time);
}

static void set_default_daily_task(esp_task_scheduler_t *task, uint8_t hour, uint8_t minute)
{
    if (task == NULL) {
        return;
    }

    *task = (esp_task_scheduler_t){
        .version = ESP_TASK_SCHEDULER_VERSION,
        .enabled = 1,
        .repeat = ESP_TASK_SCHEDULE_DAILY,
        .hour = hour,
        .minute = minute,
        .second = 0,
        .day_of_week = 0,
        .day_of_month = 1,
    };
}

static void load_daily_task(const char *key,
                            uint8_t default_hour,
                            uint8_t default_minute,
                            esp_task_scheduler_t *task)
{
    if (key == NULL || task == NULL) {
        return;
    }

    set_default_daily_task(task, default_hour, default_minute);
    esp_task_scheduler_t loaded_task;
    if (esp_task_scheduler_load(key, &loaded_task) == ESP_OK) {
        *task = loaded_task;
    }
}

static bool is_active_window_now(uint16_t on_minutes, uint16_t off_minutes, uint16_t now_minutes)
{
    if (on_minutes == off_minutes) {
        return false;
    }

    if (on_minutes < off_minutes) {
        return now_minutes >= on_minutes && now_minutes < off_minutes;
    }

    return now_minutes >= on_minutes || now_minutes < off_minutes;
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

static esp_err_t save_end_time_to_nvs(time_t end_time)
{
    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(BLACKOUT_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    if (end_time > 0) {
        err = nvs_set_i64(nvs_handle, BLACKOUT_NVS_KEY, (int64_t)end_time);
    } else {
        err = nvs_erase_key(nvs_handle, BLACKOUT_NVS_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);
    return err;
}

static esp_err_t load_end_time_from_nvs(time_t *end_time)
{
    if (end_time == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t nvs_ready_err = ensure_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(BLACKOUT_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    int64_t stored_end_time = 0;
    err = nvs_get_i64(nvs_handle, BLACKOUT_NVS_KEY, &stored_end_time);
    nvs_close(nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    *end_time = (time_t)stored_end_time;
    return ESP_OK;
}

static void apply_schedule_state_after_blackout(void)
{
    time_t now = 0;
    struct tm local_time = {0};
    if (!get_current_local_time(&now, &local_time)) {
        ESP_LOGW(TAG, "Skipping post-blackout schedule apply because local time is not valid yet");
        return;
    }

    const uint16_t now_minutes = (uint16_t)(local_time.tm_hour * 60 + local_time.tm_min);

    esp_task_scheduler_t light_on_task;
    esp_task_scheduler_t light_off_task;
    esp_task_scheduler_t co2_on_task;
    esp_task_scheduler_t co2_off_task;
    load_daily_task("light_on", 12, 0, &light_on_task);
    load_daily_task("light_off", 19, 30, &light_off_task);
    load_daily_task("co2_on", 8, 0, &co2_on_task);
    load_daily_task("co2_off", 20, 0, &co2_off_task);

    const uint16_t light_on_minutes = (uint16_t)(light_on_task.hour * 60 + light_on_task.minute);
    const uint16_t light_off_minutes = (uint16_t)(light_off_task.hour * 60 + light_off_task.minute);
    const uint16_t co2_on_minutes = (uint16_t)(co2_on_task.hour * 60 + co2_on_task.minute);
    const uint16_t co2_off_minutes = (uint16_t)(co2_off_task.hour * 60 + co2_off_task.minute);

    const bool light_should_be_on = is_active_window_now(light_on_minutes, light_off_minutes, now_minutes);
    const bool co2_should_be_on = is_active_window_now(co2_on_minutes, co2_off_minutes, now_minutes);

    light_control(light_should_be_on);
    co2_control(co2_should_be_on);

    ESP_LOGI(TAG,
             "Blackout ended: restored schedule state (light=%s co2=%s)",
             light_should_be_on ? "ON" : "OFF",
             co2_should_be_on ? "ON" : "OFF");
}

static void monitor_task(void *arg)
{
    (void)arg;

    while (true) {
        bool active = false;
        time_t end_time = 0;

        if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            active = s_active;
            end_time = s_end_time;
            xSemaphoreGive(s_lock);
        }

        if (active) {
            time_t now = 0;
            struct tm local_time = {0};
            if (get_current_local_time(&now, &local_time) && now >= end_time) {
                if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                    s_active = false;
                    s_end_time = 0;
                    xSemaphoreGive(s_lock);
                }

                esp_err_t persist_err = save_end_time_to_nvs(0);
                if (persist_err != ESP_OK) {
                    ESP_LOGW(TAG, "Failed to clear blackout state from NVS: %s", esp_err_to_name(persist_err));
                }

                apply_schedule_state_after_blackout();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(BLACKOUT_MONITOR_PERIOD_MS));
    }
}

esp_err_t blackout_protocol_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    time_t loaded_end_time = 0;
    esp_err_t load_err = load_end_time_from_nvs(&loaded_end_time);
    if (load_err == ESP_OK && loaded_end_time > 0) {
        bool should_keep_active = true;

        time_t now = 0;
        struct tm local_time = {0};
        if (get_current_local_time(&now, &local_time) && now >= loaded_end_time) {
            should_keep_active = false;
        }

        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_active = should_keep_active;
            s_end_time = should_keep_active ? loaded_end_time : 0;
            xSemaphoreGive(s_lock);
        }

        if (should_keep_active) {
            light_control(false);
            co2_control(false);
            ESP_LOGI(TAG, "Recovered active blackout from NVS; forcing light and CO2 OFF");
        } else {
            esp_err_t clear_err = save_end_time_to_nvs(0);
            if (clear_err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to clear expired blackout from NVS: %s", esp_err_to_name(clear_err));
            }
        }
    } else if (load_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to load blackout state from NVS: %s", esp_err_to_name(load_err));
    }

    if (s_monitor_task_handle == NULL) {
        BaseType_t created = xTaskCreate(monitor_task,
                                         "blackout_monitor",
                                         4096,
                                         NULL,
                                         4,
                                         &s_monitor_task_handle);
        if (created != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }

    return ESP_OK;
}

esp_err_t blackout_protocol_activate(void)
{
    if (s_lock == NULL) {
        esp_err_t init_err = blackout_protocol_init();
        if (init_err != ESP_OK) {
            return init_err;
        }
    }

    time_t now = 0;
    struct tm local_time = {0};
    if (!get_current_local_time(&now, &local_time)) {
        return ESP_ERR_INVALID_STATE;
    }

    const time_t next_end_time = now + BLACKOUT_DURATION_SECONDS;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_active = true;
    s_end_time = next_end_time;
    xSemaphoreGive(s_lock);

    esp_err_t persist_err = save_end_time_to_nvs(next_end_time);
    if (persist_err != ESP_OK) {
        return persist_err;
    }

    light_control(false);
    co2_control(false);

    ESP_LOGI(TAG, "Blackout activated for 96 hours (until epoch %lld)", (long long)next_end_time);
    return ESP_OK;
}

esp_err_t blackout_protocol_abort(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_active = false;
    s_end_time = 0;
    xSemaphoreGive(s_lock);

    esp_err_t persist_err = save_end_time_to_nvs(0);
    if (persist_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to clear blackout state from NVS: %s", esp_err_to_name(persist_err));
        return persist_err;
    }

    apply_schedule_state_after_blackout();
    ESP_LOGI(TAG, "Blackout aborted; restored schedule state");
    return ESP_OK;
}

bool blackout_protocol_is_active(void)
{
    bool active = false;

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        active = s_active;
        xSemaphoreGive(s_lock);
    }

    return active;
}

time_t blackout_protocol_get_end_time(void)
{
    time_t end_time = 0;

    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        end_time = s_end_time;
        xSemaphoreGive(s_lock);
    }

    return end_time;
}
