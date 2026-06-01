#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "nvs.h"
#include <stdio.h>
#include <time.h>

#include "ssd1306.h"
#include "aquarium_log.h"
#include "esp32_wifi_manager.h"
#include "esp_timesync_scheduler.h"
#include "sdkconfig.h"
#include "esp_ds18b20.h"
#include "esp_temperature_control.h"
#include "io_manager.h"
#include "blackout_protocol.h"
#include "light_control_mode.h"
#include "sensor_roles.h"
#include "socket_server.h"
#include "web_server.h"

static const char *TAG = "app";
static ssd1306_t g_display;
static bool g_display_ok = false;
static httpd_handle_t g_web_server = NULL;

#define TASK_SCHED_NAMESPACE "task_sched"
#define PUMP_SCHEDULE_DAYS_KEY "pump_days"
#define PUMP_SCHEDULE_DAYS_MAX 3650U

static bool is_valid_ds18b20_temperature(float value)
{
	return value >= -55.0f && value <= 125.0f;
}

static float read_water_temperature(void)
{
	float temp = sensor_roles_read_aquarium_temperature();
	if (is_valid_ds18b20_temperature(temp)) {
		return temp;
	}

	return -100.0f;
}

static uint32_t load_pump_schedule_days(void)
{
	nvs_handle_t nvs_handle;
	uint32_t days = 0;

	esp_err_t open_err = nvs_open(TASK_SCHED_NAMESPACE, NVS_READONLY, &nvs_handle);
	if (open_err != ESP_OK) {
		return 0;
	}

	esp_err_t get_err = nvs_get_u32(nvs_handle, PUMP_SCHEDULE_DAYS_KEY, &days);
	nvs_close(nvs_handle);
	if (get_err != ESP_OK) {
		return 0;
	}

	if (days > PUMP_SCHEDULE_DAYS_MAX) {
		return PUMP_SCHEDULE_DAYS_MAX;
	}

	return days;
}

static esp_err_t save_pump_schedule_days(uint32_t days)
{
	if (days > PUMP_SCHEDULE_DAYS_MAX) {
		return ESP_ERR_INVALID_ARG;
	}

	nvs_handle_t nvs_handle;
	esp_err_t err = nvs_open(TASK_SCHED_NAMESPACE, NVS_READWRITE, &nvs_handle);
	if (err != ESP_OK) {
		return err;
	}

	err = nvs_set_u32(nvs_handle, PUMP_SCHEDULE_DAYS_KEY, days);
	if (err == ESP_OK) {
		err = nvs_commit(nvs_handle);
	}

	nvs_close(nvs_handle);
	return err;
}

static void on_wifi_connected(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
	(void)arg;

	if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP && event_data != NULL) {
		ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
		ESP_LOGI(TAG, "Wi-Fi connected, got IP: " IPSTR, IP2STR(&event->ip_info.ip));
		ESP_ERROR_CHECK(aquarium_log_start());
		if (g_web_server == NULL) {
			g_web_server = start_webserver();
			if (g_web_server != NULL) {
				ESP_LOGI(TAG, "Web server started");
			} else {
				ESP_LOGE(TAG, "Failed to start web server");
			}
		}

		esp_err_t socket_server_err = socket_server_start();
		if (socket_server_err != ESP_OK) {
			ESP_LOGE(TAG, "Failed to start socket server: %s", esp_err_to_name(socket_server_err));
		} else {
			ESP_LOGI(TAG, "Socket server started on port 9090");
		}
	}
}

static void on_wifi_disconnected(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
	(void)arg;
	(void)event_base;
	(void)event_id;
	(void)event_data;

	esp_err_t stop_err = socket_server_stop();
	if (stop_err != ESP_OK) {
		ESP_LOGW(TAG, "Socket server stop request failed: %s", esp_err_to_name(stop_err));
	}
}

static void on_max_temperature_reached(float current_temp, float max_temp, void *user_ctx)
{
	(void)user_ctx;

	/*
	ESP_LOGW(TAG,
			 "Max temperature reached: %.1fC >= %.1fC. Increasing fan speed.",
			 current_temp,
			 max_temp);
			 */
	fan_speed_increase();
	heat_control(false);
}

static void on_min_temperature_reached(float current_temp, float min_temp, void *user_ctx)
{
	(void)user_ctx;
	float sensor_temp = sensor_roles_read_aquarium_temperature();
	if (!is_valid_ds18b20_temperature(sensor_temp) || !is_valid_ds18b20_temperature(current_temp)) {
		ESP_LOGW(TAG,
				 "Skipping heater ON: invalid sensor temperature (sensor=%.1fC, current=%.1fC)",
				 sensor_temp,
				 current_temp);
		return;
	}
	/*
	ESP_LOGI(TAG,
			 "Temperature below min threshold: %.1fC < %.1fC. Turning on heater.",
			 current_temp,
			 min_temp);
			 */
	heat_control(true);
	fan_stop();
}
static void on_normal_temperature(float current_temp, void *user_ctx)
{
	(void)user_ctx;
	/*
	ESP_LOGI(TAG,
			 "Temperature back to normal: %.1fC. turning off heater and fan.",
			 current_temp);
			 */
	fan_stop();
	heat_control(false);
	//fan_adjust_for_normal_temperature();
}


static void task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	const char *name = (const char *)user_ctx;
	time_t now = 0;
	struct tm local = {0};
	time(&now);
	localtime_r(&now, &local);

	ESP_LOGI(TAG,
			 "Task fired: key=%s name=%s repeat=%u at %04d-%02d-%02d %02d:%02d:%02d",
			 task_key,
			 name,
			 (unsigned)task->repeat,
			 local.tm_year + 1900,
			 local.tm_mon + 1,
			 local.tm_mday,
			 local.tm_hour,
			 local.tm_min,
			 local.tm_sec);
}

static	esp_task_scheduler_t light_on_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 1,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 12,
		.minute = 0,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static	esp_task_scheduler_t light_off_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 1,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 19,
		.minute = 30,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static void light_on_task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	(void)task;
	(void)user_ctx;

	if (light_control_mode_is_socket()) {
		ESP_LOGI(TAG, "Skipping scheduled light ON because light control source is socket");
		return;
	}

	time_t now = 0;
	struct tm local = {0};
	time(&now);
	localtime_r(&now, &local);

	int now_mins = local.tm_hour * 60 + local.tm_min;

	/* Always load the current off-time from NVS so that web-UI changes
	 * are respected without requiring a reboot. Fall back to the compiled
	 * default only if the NVS read fails. */
	esp_task_scheduler_t current_off_task;
	int off_h, off_m;
	if (esp_task_scheduler_load("light_off", &current_off_task) == ESP_OK) {
		off_h = current_off_task.hour;
		off_m = current_off_task.minute;
	} else {
		off_h = light_off_task.hour;
		off_m = light_off_task.minute;
	}
	int off_mins = off_h * 60 + off_m;

	if (now_mins >= off_mins) {
		ESP_LOGW(TAG, "Skipping light ON (current time %02d:%02d is past light OFF time %02d:%02d)",
				 local.tm_hour, local.tm_min, off_h, off_m);
		return;
	}

	ESP_LOGI(TAG, "Turning on light due to scheduled task: %s", task_key);
	light_control(true);
}

static void light_off_task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	(void)task;
	(void)user_ctx;

	if (light_control_mode_is_socket()) {
		ESP_LOGI(TAG, "Skipping scheduled light OFF because light control source is socket");
		return;
	}

	ESP_LOGI(TAG, "Turning off light due to scheduled task: %s", task_key);
	light_control(false);
}

static esp_task_scheduler_t co2_on_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 1,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 8,
		.minute = 0,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static esp_task_scheduler_t co2_off_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 1,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 20,
		.minute = 0,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static esp_task_scheduler_t pump_on_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 0,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 9,
		.minute = 0,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static esp_task_scheduler_t pump_off_task = {
		.version = ESP_TASK_SCHEDULER_VERSION,
		.enabled = 0,
		.repeat = ESP_TASK_SCHEDULE_DAILY,
		.hour = 9,
		.minute = 1,
		.second = 0,
		.day_of_week = 0,
		.day_of_month = 1,
	};

static void co2_on_task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	(void)task;
	(void)user_ctx;
	ESP_LOGI(TAG, "Turning on CO2 due to scheduled task: %s", task_key);
	co2_control(true);
}

static void co2_off_task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	(void)task;
	(void)user_ctx;
	ESP_LOGI(TAG, "Turning off CO2 due to scheduled task: %s", task_key);
	co2_control(false);
}

static void pump_on_task_callback(const char *task_key,
								  const esp_task_scheduler_t *task,
								  void *user_ctx)
{
	(void)task;
	(void)user_ctx;

	uint32_t days_remaining = load_pump_schedule_days();
	if (days_remaining > 0U) {
		const uint32_t next_days = days_remaining - 1U;
		esp_err_t days_save_err = save_pump_schedule_days(next_days);
		if (days_save_err != ESP_OK) {
			ESP_LOGW(TAG, "Failed to update pump schedule days: %s", esp_err_to_name(days_save_err));
		} else {
			ESP_LOGI(TAG, "Pump schedule days remaining: %lu", (unsigned long)next_days);
		}

		if (next_days == 0U) {
			esp_task_scheduler_t pump_on = {0};
			if (esp_task_scheduler_load("pump_on", &pump_on) == ESP_OK && pump_on.enabled != 0U) {
				pump_on.enabled = 0U;
				esp_err_t save_err = esp_task_scheduler_save("pump_on", &pump_on);
				if (save_err != ESP_OK) {
					ESP_LOGW(TAG, "Failed to disable pump_on after day limit reached: %s", esp_err_to_name(save_err));
				} else {
					ESP_LOGI(TAG, "Pump schedule day limit reached, disabling future pump ON tasks");
				}
			}
		}
	}

	ESP_LOGI(TAG, "Turning on pump due to scheduled task: %s", task_key);
	pump_control(true);
}

static void pump_off_task_callback(const char *task_key,
								   const esp_task_scheduler_t *task,
								   void *user_ctx)
{
	(void)task;
	(void)user_ctx;
	ESP_LOGI(TAG, "Turning off pump due to scheduled task: %s", task_key);
	pump_control(false);

	if (load_pump_schedule_days() == 0U) {
		esp_task_scheduler_t pump_on = {0};
		esp_task_scheduler_t pump_off = {0};
		if (esp_task_scheduler_load("pump_on", &pump_on) == ESP_OK &&
			esp_task_scheduler_load("pump_off", &pump_off) == ESP_OK &&
			pump_on.enabled == 0U &&
			pump_off.enabled != 0U) {
			pump_off.enabled = 0U;
			esp_err_t save_err = esp_task_scheduler_save("pump_off", &pump_off);
			if (save_err != ESP_OK) {
				ESP_LOGW(TAG, "Failed to disable pump_off after day limit reached: %s", esp_err_to_name(save_err));
			} else {
				ESP_LOGI(TAG, "Pump schedule stopped after configured day limit");
			}
		}
	}
}

static void update_temperature(void *arg)
{
	(void)arg;

	while (true) {
		float temp_c = read_water_temperature();
		if (is_valid_ds18b20_temperature(temp_c)) {
			esp_temperature_control_update_current_temperature(temp_c);
		} else {
			ESP_LOGW(TAG, "Leitura de temperatura fora do intervalo valido: %.1fC", temp_c);
		}

		// Check for stuck sensor readings
		int num_sensors = esp_ds18b20_get_device_count();
		if (num_sensors > 0) {
			int aquarium_sensor_idx = sensor_roles_get_aquarium_sensor_index();
			if (aquarium_sensor_idx >= 0 && aquarium_sensor_idx < num_sensors) {
				int64_t stuck_duration = esp_ds18b20_get_stuck_duration_seconds(aquarium_sensor_idx);
				
				if (esp_ds18b20_is_reading_stuck(aquarium_sensor_idx)) {
					// Stuck reading detected - restart system to recover
					float stuck_temp = esp_ds18b20_get_readings(aquarium_sensor_idx);
					ESP_LOGW(TAG, "CRITICAL: Aquarium temperature sensor stuck at %.1fC for %lld seconds. Restarting system...", 
							stuck_temp, stuck_duration);
					vTaskDelay(pdMS_TO_TICKS(100));  // Brief delay to ensure log is flushed
					esp_restart();
				}
			}
		}

		vTaskDelay(pdMS_TO_TICKS(3000));
	}
}

static void display_clock_task(void *pvParameters)
{
	ssd1306_t *display = (ssd1306_t *)pvParameters;
	char time_text[6] = "--:--";
	char temp_text[16] = "--.-C";
	char fan_text[5] = "VENT";
	char heater_text[4] = "AQ";	

	while (true) {
		time_t now = time(NULL);
		struct tm local_tm = {0};
		bool fan_on = is_fan_on();
		bool heater_on = is_heater_on();	
		if (localtime_r(&now, &local_tm) != NULL && local_tm.tm_year > (2020 - 1900)) {
			snprintf(time_text, sizeof(time_text), "%02d:%02d", local_tm.tm_hour, local_tm.tm_min);
		} else {
			snprintf(time_text, sizeof(time_text), "--:--");
		}

		float temp_c = sensor_roles_read_aquarium_temperature();
		if (is_valid_ds18b20_temperature(temp_c)) {
			snprintf(temp_text, sizeof(temp_text), "%.1fC", temp_c);
		} else {
			snprintf(temp_text, sizeof(temp_text), "--.-C");
		}

		ssd1306_clear(display);
		ssd1306_select_font(display, SSD1306_FONT_FREE_SANS_18PT);
		ssd1306_set_cursor(display, 0, 28);
		//ssd1306_print(display, time_text, true);
		ssd1306_print(display, temp_text, true);

		ssd1306_select_font(display, SSD1306_FONT_TINY_5X7);
		ssd1306_set_cursor(display, 96, 12);
		//ssd1306_print(display, temp_text, true);
		ssd1306_print(display, time_text, true);


		if(fan_on){
			ssd1306_set_cursor(display, 96, 24);
			ssd1306_print(display, fan_text, true);
		}
		if(heater_on){
			ssd1306_set_cursor(display, 96, 24);
			ssd1306_print(display, heater_text, true);
		}

		esp_err_t flush_err = ssd1306_flush(display);
		if (flush_err != ESP_OK) {
			ESP_LOGW(TAG, "Falha ao atualizar display: %s", esp_err_to_name(flush_err));
		}

		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

void app_main(void)
{
	ssd1306_config_t cfg = SSD1306_CONFIG_DEFAULT();
	const esp_app_desc_t *app_desc = esp_app_get_description();
	cfg.i2c_freq_hz = 100000;

	/* Force pump output to a safe OFF state as early as possible at boot. */
	if (AQUARIUM_GPIO_PUMP >= 0 && AQUARIUM_GPIO_PUMP < GPIO_NUM_MAX) {
		gpio_config_t pump_gpio_cfg = {
			.pin_bit_mask = (1ULL << (uint32_t)AQUARIUM_GPIO_PUMP),
			.mode = GPIO_MODE_OUTPUT,
			.pull_up_en = GPIO_PULLUP_DISABLE,
			.pull_down_en = GPIO_PULLDOWN_DISABLE,
			.intr_type = GPIO_INTR_DISABLE,
		};
		esp_err_t pump_cfg_err = gpio_config(&pump_gpio_cfg);
		if (pump_cfg_err == ESP_OK) {
			(void)gpio_set_level((gpio_num_t)AQUARIUM_GPIO_PUMP, PUMP_GPIO_LEVEL_OFF);
		} else {
			ESP_LOGW(TAG, "Failed to force pump OFF at startup: %s", esp_err_to_name(pump_cfg_err));
		}
	}

	ESP_LOGI(TAG, "Starting %s version %s", app_desc->project_name, app_desc->version);

	esp_err_t display_err = ssd1306_init(&g_display, &cfg);
	if (display_err != ESP_OK) {
		ESP_LOGW(TAG, "SSD1306 init failed (%s) - display disabled", esp_err_to_name(display_err));
	} else {
		g_display_ok = true;
		ESP_LOGI(TAG, "SSD1306 component inicializado em SDA=%d SCL=%d addr=0x%02X", cfg.sda_io_num, cfg.scl_io_num, cfg.i2c_address);
	}


	esp_timesync_scheduler_config_t scheduler_cfg = {
		.ntp_server = "pool.ntp.org",
		.check_period_ms = 60000,
		.sync_timeout_ms = 15000,
	};

	ESP_ERROR_CHECK(aquarium_log_init());
	ESP_ERROR_CHECK(light_control_mode_init());
	ESP_ERROR_CHECK(sensor_roles_init());
	ESP_ERROR_CHECK(wifi_manager_start());
	ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,
										  IP_EVENT_STA_GOT_IP,
										  &on_wifi_connected,
										  NULL));
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,
								  WIFI_EVENT_STA_DISCONNECTED,
								  &on_wifi_disconnected,
								  NULL));
	//wifi_init_sta();
	esp_err_t print_cfg_err = wifi_print_saved_configs();
	if (print_cfg_err == ESP_ERR_NOT_FOUND) {
		ESP_LOGW(TAG, "Nenhuma configuracao Wi-Fi salva");
	} else if (print_cfg_err != ESP_OK) {
		ESP_LOGW(TAG, "Falha ao listar configuracoes Wi-Fi salvas: %s", esp_err_to_name(print_cfg_err));
	}
	ESP_ERROR_CHECK(esp_timesync_scheduler_set_timezone("UTC+3"));
	ESP_ERROR_CHECK(esp_timesync_scheduler_start(&scheduler_cfg));

	/*
	ESP_ERROR_CHECK(esp_task_scheduler_save("feed_morn", &feeding_task));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("feed_morn",
														 task_callback,
														 (void *)"Morning feeding"));
*/

	// Only save the hardcoded default on first boot (when NVS has no entry yet).
	// On subsequent boots, the previously-saved user value is kept in NVS and
	// register_callback loads it internally.
	{
		esp_task_scheduler_t tmp;
		if (esp_task_scheduler_load("light_on", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("light_on", &light_on_task));
		}
		if (esp_task_scheduler_load("light_off", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("light_off", &light_off_task));
		}
		if (esp_task_scheduler_load("co2_on", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("co2_on", &co2_on_task));
		}
		if (esp_task_scheduler_load("co2_off", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("co2_off", &co2_off_task));
		}
		if (esp_task_scheduler_load("pump_on", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("pump_on", &pump_on_task));
		}
		if (esp_task_scheduler_load("pump_off", &tmp) != ESP_OK) {
			ESP_ERROR_CHECK(esp_task_scheduler_save("pump_off", &pump_off_task));
		}
	}

	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("light_on",
														 light_on_task_callback,
														 (void *)"Light ON"));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("light_off",
														 light_off_task_callback,
														 (void *)"Light OFF"));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("co2_on",
														 co2_on_task_callback,
														 (void *)"CO2 ON"));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("co2_off",
														 co2_off_task_callback,
														 (void *)"CO2 OFF"));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("pump_on",
														 pump_on_task_callback,
														 (void *)"Pump ON"));
	ESP_ERROR_CHECK(esp_task_scheduler_register_callback("pump_off",
														 pump_off_task_callback,
														 (void *)"Pump OFF"));

	if (g_display_ok) {
		xTaskCreate(display_clock_task, "display_clock", 6144, &g_display, 5, NULL);
	} else {
		ESP_LOGW(TAG, "Display nao inicializado, display_clock_task nao sera criada");
	}
	xTaskCreate(esp_ds18b20_task, "DS18B20_MANAGER", configMINIMAL_STACK_SIZE * 8, NULL, 5, NULL);
	ESP_ERROR_CHECK(io_manager_task_init());
	ESP_ERROR_CHECK(blackout_protocol_init());
	filter_pause_init();

	ESP_ERROR_CHECK(esp_temperature_control_init(
		ESP_TEMPERATURE_CONTROL_DEFAULT_MIN_C,
		ESP_TEMPERATURE_CONTROL_DEFAULT_MAX_C,
		on_min_temperature_reached,
		NULL,
		on_max_temperature_reached,
		NULL,
		on_normal_temperature,
		NULL));
		xTaskCreate(update_temperature, "update_temperature", configMINIMAL_STACK_SIZE * 8, NULL, 5, NULL);

	while (true) {
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}
