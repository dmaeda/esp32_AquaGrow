#include "aquarium_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_ds18b20.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_temperature_control.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp32_wifi_manager.h"
#include "io_manager.h"
#include "sensor_roles.h"

static const char *TAG = "aquarium_log";

//#define AQUARIUM_LOG_POST_URL "http://YOUR_SERVER/api/logs"
#define AQUARIUM_LOG_POST_URL "http://danielmaeda.x10.network/log.php"
#define AQUARIUM_LOG_NVS_NAMESPACE "storage"
#define AQUARIUM_LOG_NVS_KEY_INTERVAL "log_freq_s"
#define AQUARIUM_LOG_NVS_KEY_AQUARIUM_ID "aquarium_id"

#define AQUARIUM_LOG_AQUARIUM_ID AQUARIUM_LOG_DEFAULT_AQUARIUM_ID
#define AQUARIUM_LOG_AUTH_HASH "tRjc6WnVB38pbQztHEm.22knvYX2Pznl5IlRylE"
#define AQUARIUM_LOG_HTTP_TIMEOUT_MS 30000
#define AQUARIUM_LOG_HTTP_RETRY_COUNT 3
#define AQUARIUM_LOG_HTTP_RETRY_DELAY_MS 2000

/* Set to 1 to log real DS18B20 readings. */
#define AQUARIUM_LOG_HAS_DS18B20 1

static SemaphoreHandle_t s_interval_lock = NULL;
static TaskHandle_t s_log_task_handle = NULL;
static uint32_t s_log_interval_seconds = AQUARIUM_LOG_DEFAULT_INTERVAL_SECONDS;
static uint32_t s_aquarium_id = AQUARIUM_LOG_DEFAULT_AQUARIUM_ID;

static void aquarium_log_task(void *arg);

static bool is_valid_temperature(float temperature_c)
{
	return isfinite(temperature_c) && temperature_c >= -55.0f && temperature_c <= 125.0f;
}

static void build_log_timestamp_utc(char *buffer, size_t buffer_size)
{
	time_t now = time(NULL);
	struct tm utc_time = {0};

	if (buffer == NULL || buffer_size == 0) {
		return;
	}

	if (gmtime_r(&now, &utc_time) == NULL) {
		snprintf(buffer, buffer_size, "1970-01-01T00:00:00");
		return;
	}

	if (strftime(buffer, buffer_size, "%Y-%m-%dT%H:%M:%S", &utc_time) == 0) {
		snprintf(buffer, buffer_size, "1970-01-01T00:00:00");
	}
}

#if !AQUARIUM_LOG_HAS_DS18B20
static float get_simulated_temperature(void)
{
	/* Random float in [24.0, 27.0] with 0.1 °C resolution */
	return 24.0f + (float)(esp_random() % 31) * 0.1f;
}
#endif

static float get_current_water_temperature(void)
{
#if !AQUARIUM_LOG_HAS_DS18B20
	return get_simulated_temperature();
#else
	const float control_temperature = esp_temperature_control_get_current_temperature();
	if (is_valid_temperature(control_temperature)) {
		return control_temperature;
	}

	const float sensor_temperature = sensor_roles_read_aquarium_temperature();
	if (is_valid_temperature(sensor_temperature)) {
		return sensor_temperature;
	}

	return 0.0f;
#endif
}

static float get_current_ambient_temperature(void)
{
#if !AQUARIUM_LOG_HAS_DS18B20
	return get_simulated_temperature();
#else
	const float ambient_temperature = sensor_roles_read_ambient_temperature();
	if (is_valid_temperature(ambient_temperature)) {
		return ambient_temperature;
	}

	return get_current_water_temperature();
#endif
}

static esp_err_t build_aquarium_log_json(char **payload)
{
	if (payload == NULL) {
		return ESP_ERR_INVALID_ARG;
	}

	*payload = NULL;

	char log_time[32] = {0};
	build_log_timestamp_utc(log_time, sizeof(log_time));

	const float water_temperature = get_current_water_temperature();
	const float ambient_temperature = get_current_ambient_temperature();
	const io_water_level_state_t water_level_state = io_get_water_level_state();
	const char *water_level_label = io_get_water_level_label();
	if (water_level_label == NULL) {
		water_level_label = "UNKNOWN";
	}

	const int required = snprintf(NULL,
							 0,
							 "{\"aquarium_id\":%lu,\"auth_hash\":\"%s\",\"temperature\":%.1f,\"log_time\":\"%s\",\"ambient_temperature\":%.1f,\"heater_status\":%d,\"fan_status\":%u,\"light_status\":%d,\"co2_status\":%d,\"filter_status\":%d,\"water_level\":\"%s\",\"water_level_normal\":%d}",
							 (unsigned long)s_aquarium_id,
							 AQUARIUM_LOG_AUTH_HASH,
							 water_temperature,
							 log_time,
							 ambient_temperature,
							 is_heater_on() ? 1 : 0,
							 (unsigned int)get_fan_intensity(),
							 is_light_on() ? 1 : 0,
							 is_co2_on() ? 1 : 0,
							 is_filter_on() ? 1 : 0,
							 water_level_label,
							 water_level_state == IO_WATER_LEVEL_HIGH ? 1 : 0);
	if (required < 0) {
		return ESP_FAIL;
	}

	char *json_payload = (char *)malloc((size_t)required + 1U);
	if (json_payload == NULL) {
		return ESP_ERR_NO_MEM;
	}

	const int written = snprintf(json_payload,
						 (size_t)required + 1U,
						 "{\"aquarium_id\":%lu,\"auth_hash\":\"%s\",\"temperature\":%.1f,\"log_time\":\"%s\",\"ambient_temperature\":%.1f,\"heater_status\":%d,\"fan_status\":%u,\"light_status\":%d,\"co2_status\":%d,\"filter_status\":%d,\"water_level\":\"%s\",\"water_level_normal\":%d}",
						 (unsigned long)s_aquarium_id,
						 AQUARIUM_LOG_AUTH_HASH,
						 water_temperature,
						 log_time,
						 ambient_temperature,
						 is_heater_on() ? 1 : 0,
						 (unsigned int)get_fan_intensity(),
						 is_light_on() ? 1 : 0,
						 is_co2_on() ? 1 : 0,
						 is_filter_on() ? 1 : 0,
						 water_level_label,
						 water_level_state == IO_WATER_LEVEL_HIGH ? 1 : 0);
	if (written < 0 || written > required) {
		free(json_payload);
		return ESP_FAIL;
	}

	*payload = json_payload;

	return ESP_OK;
}

static void ensure_interval_lock(void)
{
	if (s_interval_lock == NULL) {
		s_interval_lock = xSemaphoreCreateMutex();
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

static esp_err_t load_interval_from_nvs(uint32_t *interval_seconds)
{
	if (interval_seconds == NULL) {
		return ESP_ERR_INVALID_ARG;
	}

	esp_err_t nvs_ready_err = ensure_nvs_ready();
	if (nvs_ready_err != ESP_OK) {
		return nvs_ready_err;
	}

	nvs_handle_t nvs_handle = 0;
	esp_err_t err = nvs_open(AQUARIUM_LOG_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	uint32_t stored_interval = 0;
	err = nvs_get_u32(nvs_handle, AQUARIUM_LOG_NVS_KEY_INTERVAL, &stored_interval);
	nvs_close(nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	if (stored_interval < AQUARIUM_LOG_MIN_INTERVAL_SECONDS ||
		stored_interval > AQUARIUM_LOG_MAX_INTERVAL_SECONDS) {
		return ESP_ERR_INVALID_SIZE;
	}

	*interval_seconds = stored_interval;
	return ESP_OK;
}

static esp_err_t load_aquarium_id_from_nvs(uint32_t *aquarium_id)
{
	if (aquarium_id == NULL) {
		return ESP_ERR_INVALID_ARG;
	}

	esp_err_t nvs_ready_err = ensure_nvs_ready();
	if (nvs_ready_err != ESP_OK) {
		return nvs_ready_err;
	}

	nvs_handle_t nvs_handle = 0;
	esp_err_t err = nvs_open(AQUARIUM_LOG_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	uint32_t stored_id = 0;
	err = nvs_get_u32(nvs_handle, AQUARIUM_LOG_NVS_KEY_AQUARIUM_ID, &stored_id);
	nvs_close(nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	if (stored_id < AQUARIUM_LOG_MIN_AQUARIUM_ID || stored_id > AQUARIUM_LOG_MAX_AQUARIUM_ID) {
		return ESP_ERR_INVALID_SIZE;
	}

	*aquarium_id = stored_id;
	return ESP_OK;
}

static esp_err_t save_aquarium_id_to_nvs(uint32_t aquarium_id)
{
	esp_err_t nvs_ready_err = ensure_nvs_ready();
	if (nvs_ready_err != ESP_OK) {
		return nvs_ready_err;
	}

	nvs_handle_t nvs_handle = 0;
	esp_err_t err = nvs_open(AQUARIUM_LOG_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	err = nvs_set_u32(nvs_handle, AQUARIUM_LOG_NVS_KEY_AQUARIUM_ID, aquarium_id);
	if (err == ESP_OK) {
		err = nvs_commit(nvs_handle);
	}

	nvs_close(nvs_handle);
	return err;
}

static esp_err_t save_interval_to_nvs(uint32_t interval_seconds)
{
	esp_err_t nvs_ready_err = ensure_nvs_ready();
	if (nvs_ready_err != ESP_OK) {
		return nvs_ready_err;
	}

	nvs_handle_t nvs_handle = 0;
	esp_err_t err = nvs_open(AQUARIUM_LOG_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	err = nvs_set_u32(nvs_handle, AQUARIUM_LOG_NVS_KEY_INTERVAL, interval_seconds);
	if (err == ESP_OK) {
		err = nvs_commit(nvs_handle);
	}

	nvs_close(nvs_handle);
	return err;
}

static esp_err_t send_aquarium_log_once(void)
{
	char *json_payload = NULL;
	char response_body[128] = {0};
	esp_err_t payload_err = build_aquarium_log_json(&json_payload);
	if (payload_err != ESP_OK) {
		ESP_LOGE(TAG, "Failed to build aquarium log payload: %s", esp_err_to_name(payload_err));
		return payload_err;
	}

	esp_http_client_config_t config = {
		.url = AQUARIUM_LOG_POST_URL,
		.method = HTTP_METHOD_POST,
		.timeout_ms = AQUARIUM_LOG_HTTP_TIMEOUT_MS,
	};

	esp_err_t last_err = ESP_FAIL;
	for (int attempt = 1; attempt <= AQUARIUM_LOG_HTTP_RETRY_COUNT; ++attempt) {
		esp_http_client_handle_t client = esp_http_client_init(&config);
		if (client == NULL) {
			ESP_LOGE(TAG, "Failed to create HTTP client for aquarium log");
			free(json_payload);
			return ESP_FAIL;
		}

		response_body[0] = '\0';
		esp_http_client_set_header(client, "Content-Type", "application/json");
		esp_http_client_set_header(client, "Connection", "close");
		esp_http_client_set_post_field(client, json_payload, strlen(json_payload));

		esp_err_t err = esp_http_client_perform(client);
		if (err != ESP_OK) {
			last_err = err;
			ESP_LOGW(TAG,
					 "Attempt %d/%d failed to send aquarium log: %s",
					 attempt,
					 AQUARIUM_LOG_HTTP_RETRY_COUNT,
					 esp_err_to_name(err));
			esp_http_client_cleanup(client);

			if (attempt < AQUARIUM_LOG_HTTP_RETRY_COUNT) {
				vTaskDelay(pdMS_TO_TICKS(AQUARIUM_LOG_HTTP_RETRY_DELAY_MS));
			}
			continue;
		}

		const int status_code = esp_http_client_get_status_code(client);
		const int body_len = esp_http_client_read_response(client, response_body, sizeof(response_body) - 1);
		if (body_len > 0) {
			response_body[body_len] = '\0';
		}

		esp_http_client_cleanup(client);

		if (status_code < 200 || status_code >= 300) {
			ESP_LOGE(TAG,
					 "Aquarium log rejected by server, HTTP %d response=%s payload=%s",
					 status_code,
					 body_len > 0 ? response_body : "<empty>",
					 json_payload);
			free(json_payload);
			return ESP_FAIL;
		}

		ESP_LOGI(TAG,
				 "Aquarium log sent successfully, HTTP %d response=%s payload=%s",
				 status_code,
				 body_len > 0 ? response_body : "<empty>",
				 json_payload);
		free(json_payload);
		return ESP_OK;
	}

	ESP_LOGE(TAG, "Failed to send aquarium log after %d attempts: %s payload=%s",
			 AQUARIUM_LOG_HTTP_RETRY_COUNT,
			 esp_err_to_name(last_err),
			 json_payload);
	free(json_payload);
	return last_err;
}

esp_err_t aquarium_log_init(void)
{
	ensure_interval_lock();
	if (s_interval_lock == NULL) {
		return ESP_ERR_NO_MEM;
	}

	esp_err_t nvs_ready_err = ensure_nvs_ready();
	if (nvs_ready_err != ESP_OK) {
		ESP_LOGW(TAG, "Failed to initialize NVS for aquarium log: %s", esp_err_to_name(nvs_ready_err));
	}

	uint32_t stored_interval = 0;
	esp_err_t load_err = load_interval_from_nvs(&stored_interval);
	if (load_err == ESP_OK) {
		s_log_interval_seconds = stored_interval;
	} else if (load_err != ESP_ERR_NVS_NOT_FOUND) {
		ESP_LOGW(TAG, "Failed to load log interval from NVS: %s", esp_err_to_name(load_err));
	}

	uint32_t stored_id = 0;
	esp_err_t id_load_err = load_aquarium_id_from_nvs(&stored_id);
	if (id_load_err == ESP_OK) {
		s_aquarium_id = stored_id;
	} else if (id_load_err != ESP_ERR_NVS_NOT_FOUND) {
		ESP_LOGW(TAG, "Failed to load aquarium ID from NVS: %s", esp_err_to_name(id_load_err));
	}

	return ESP_OK;
}

esp_err_t aquarium_log_start(void)
{
	if (s_log_task_handle != NULL) {
		return ESP_OK;
	}

	BaseType_t task_created = xTaskCreate(aquarium_log_task,
								  "aquarium_log",
								  6144,
								  NULL,
								  5,
								  &s_log_task_handle);
	if (task_created != pdPASS) {
		ESP_LOGE(TAG, "Failed to create aquarium log task");
		return ESP_ERR_NO_MEM;
	}

	return ESP_OK;
}

uint32_t aquarium_log_get_interval_seconds(void)
{
	uint32_t interval_seconds = s_log_interval_seconds;

	ensure_interval_lock();
	if (s_interval_lock != NULL && xSemaphoreTake(s_interval_lock, portMAX_DELAY) == pdTRUE) {
		interval_seconds = s_log_interval_seconds;
		xSemaphoreGive(s_interval_lock);
	}

	return interval_seconds;
}

uint32_t aquarium_log_get_aquarium_id(void)
{
	return s_aquarium_id;
}

esp_err_t aquarium_log_set_aquarium_id(uint32_t aquarium_id)
{
	if (aquarium_id < AQUARIUM_LOG_MIN_AQUARIUM_ID || aquarium_id > AQUARIUM_LOG_MAX_AQUARIUM_ID) {
		return ESP_ERR_INVALID_ARG;
	}

	s_aquarium_id = aquarium_id;

	esp_err_t err = save_aquarium_id_to_nvs(aquarium_id);
	if (err == ESP_OK) {
		ESP_LOGI(TAG, "Updated aquarium ID to %lu", (unsigned long)aquarium_id);
	}
	return err;
}

esp_err_t aquarium_log_set_interval_seconds(uint32_t interval_seconds)
{
	if (interval_seconds < AQUARIUM_LOG_MIN_INTERVAL_SECONDS ||
		interval_seconds > AQUARIUM_LOG_MAX_INTERVAL_SECONDS) {
		return ESP_ERR_INVALID_ARG;
	}

	ensure_interval_lock();
	if (s_interval_lock == NULL) {
		return ESP_ERR_NO_MEM;
	}

	if (xSemaphoreTake(s_interval_lock, portMAX_DELAY) != pdTRUE) {
		return ESP_FAIL;
	}

	const uint32_t previous_interval = s_log_interval_seconds;
	if (previous_interval == interval_seconds) {
		xSemaphoreGive(s_interval_lock);
		return ESP_OK;
	}

	s_log_interval_seconds = interval_seconds;
	xSemaphoreGive(s_interval_lock);

	esp_err_t err = save_interval_to_nvs(interval_seconds);
	if (err == ESP_OK) {
		ESP_LOGI(TAG, "Updated log send interval to %lu seconds", (unsigned long)interval_seconds);
		return ESP_OK;
	}

	if (xSemaphoreTake(s_interval_lock, portMAX_DELAY) == pdTRUE) {
		s_log_interval_seconds = previous_interval;
		xSemaphoreGive(s_interval_lock);
	}

	return err;
}

static void aquarium_log_task(void *arg)
{
	(void)arg;
	bool warned_about_url = false;
	bool warned_about_clock = false;
	uint32_t cycle = 0;

	for (;;) {
		const uint32_t interval_seconds = aquarium_log_get_interval_seconds();
		cycle++;
		ESP_LOGI(TAG, "Log task cycle=%lu interval=%lu s", (unsigned long)cycle, (unsigned long)interval_seconds);

		if (AQUARIUM_LOG_POST_URL[0] == '\0' ||
			strcmp(AQUARIUM_LOG_POST_URL, "http://YOUR_SERVER/api/logs") == 0) {
			if (!warned_about_url) {
				ESP_LOGW(TAG, "Aquarium log URL is not configured. Update AQUARIUM_LOG_POST_URL in aquarium_log.c");
				warned_about_url = true;
			}
		} else if (!is_wifi_connected()) {
			ESP_LOGW(TAG, "Skipping aquarium log send because Wi-Fi is not connected");
		} else {
			/* Wait until NTP has synced the clock: year must be >= 2016 */
			time_t now = time(NULL);
			struct tm utc_now = {0};
			const bool clock_synced = gmtime_r(&now, &utc_now) != NULL &&
			                          utc_now.tm_year >= (2016 - 1900);
			if (!clock_synced) {
				if (!warned_about_clock) {
					ESP_LOGW(TAG, "NTP time is not yet synced; sending log with fallback timestamp");
					warned_about_clock = true;
				}
			} else {
				warned_about_clock = false;
			}

			warned_about_url = false;
			(void)send_aquarium_log_once();
		}

		ESP_LOGI(TAG, "Next log attempt in %lu s", (unsigned long)interval_seconds);
		vTaskDelay(pdMS_TO_TICKS(interval_seconds * 1000U));
	}
}