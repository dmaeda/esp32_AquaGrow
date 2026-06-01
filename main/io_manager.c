#include "io_manager.h"
#include "blackout_protocol.h"
#include "remote_fan_config.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "io_manager";

#define IO_MANAGER_NVS_NAMESPACE "io_manager"
#define IO_MANAGER_NVS_KEY_FAN_MIN "fan_min"

uint16_t current_fan_intensity = 0;
static bool light_status = false;
static bool co2_status = false;
static bool filter_status = false;
static bool pump_status = false;
static uint16_t s_minimum_fan_intensity = DEFAULT_MINIMUM_FAN_INTENSITY;
static bool s_minimum_fan_intensity_loaded = false;

static TaskHandle_t g_io_task_handle = NULL;
static bool s_output_gpios_initialized = false;
static int64_t s_heater_last_on_time_us = 0;
static bool s_water_level_gpio_initialized = false;
static io_water_level_state_t s_water_level_state = IO_WATER_LEVEL_UNKNOWN;
static uint8_t s_water_level_candidate_level = 1U;
static uint8_t s_water_level_stable_level = 1U;
static uint8_t s_water_level_stable_samples = 0U;

#define HEATER_MIN_ON_TIME_US (15LL * 1000000LL)
#define PUMP_MAX_CONTINUOUS_RUN_US (300LL * 1000000LL)

/* sw_1..sw_4 are sampled every 10 ms and require 3 stable samples (30 ms).
 * This is software debouncing with active-low buttons and internal pull-ups. */
static TaskHandle_t s_user_buttons_task_handle = NULL;
static volatile uint8_t s_user_buttons_state = 0;
static int64_t s_pump_last_on_time_us = 0;
static int64_t s_pump_timed_off_deadline_us = 0;
static bool s_auto_top_off_stop_enabled = false;

#define WATER_LEVEL_DEBOUNCE_SAMPLES 3U

static esp_err_t init_user_buttons(void);
static void user_buttons_task(void *arg);
static void io_control_loop(void *arg);
static esp_err_t init_water_level_sensor(void);
static void sample_water_level_sensor(void);
static io_water_level_state_t classify_water_level_from_gpio(int gpio_level);
static const char *water_level_state_to_string(io_water_level_state_t state);
static esp_err_t ensure_io_manager_nvs_ready(void);
static esp_err_t load_minimum_fan_intensity(void);
static esp_err_t save_minimum_fan_intensity(uint16_t intensity);

static bool is_valid_control_gpio(gpio_num_t gpio)
{
    return gpio >= 0 && gpio < GPIO_NUM_MAX;
}

static io_water_level_state_t classify_water_level_from_gpio(int gpio_level)
{
    return (gpio_level == AQUARIUM_WATER_LEVEL_LOW_GPIO_LEVEL) ? IO_WATER_LEVEL_LOW : IO_WATER_LEVEL_HIGH;
}

static const char *water_level_state_to_string(io_water_level_state_t state)
{
    switch (state) {
        case IO_WATER_LEVEL_LOW:
            return "LOW";
        case IO_WATER_LEVEL_HIGH:
            return "HIGH";
        default:
            return "UNKNOWN";
    }
}

static esp_err_t init_water_level_sensor(void)
{
    if (s_water_level_gpio_initialized) {
        return ESP_OK;
    }

    if (!is_valid_control_gpio(WATER_LEVEL_SENSOR_GPIO)) {
        ESP_LOGW(TAG, "Water level sensor GPIO is not configured for this target");
        return ESP_ERR_NOT_SUPPORTED;
    }

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << (uint32_t)WATER_LEVEL_SENSOR_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        return err;
    }

    const int initial_level = gpio_get_level(WATER_LEVEL_SENSOR_GPIO);
    s_water_level_candidate_level = (uint8_t)(initial_level != 0 ? 1 : 0);
    s_water_level_stable_level = s_water_level_candidate_level;
    s_water_level_stable_samples = WATER_LEVEL_DEBOUNCE_SAMPLES;
    s_water_level_state = classify_water_level_from_gpio(initial_level);
    s_water_level_gpio_initialized = true;

    ESP_LOGI(TAG,
             "Water level sensor initialized on GPIO %d (initial state: %s)",
             WATER_LEVEL_SENSOR_GPIO,
             water_level_state_to_string(s_water_level_state));
    return ESP_OK;
}

static void sample_water_level_sensor(void)
{
    if (!s_water_level_gpio_initialized) {
        return;
    }

    const uint8_t raw_level = (uint8_t)(gpio_get_level(WATER_LEVEL_SENSOR_GPIO) != 0 ? 1 : 0);
    if (raw_level != s_water_level_candidate_level) {
        s_water_level_candidate_level = raw_level;
        s_water_level_stable_samples = 1U;
        return;
    }

    if (s_water_level_stable_samples < WATER_LEVEL_DEBOUNCE_SAMPLES) {
        s_water_level_stable_samples++;
    }

    if (s_water_level_stable_samples < WATER_LEVEL_DEBOUNCE_SAMPLES || raw_level == s_water_level_stable_level) {
        return;
    }

    s_water_level_stable_level = raw_level;
    s_water_level_state = classify_water_level_from_gpio(raw_level);

    if (s_water_level_state == IO_WATER_LEVEL_LOW) {
        ESP_LOGW(TAG,
                 "Water level outside normal range on GPIO %d: %s",
                 WATER_LEVEL_SENSOR_GPIO,
                 water_level_state_to_string(s_water_level_state));
    } else {
        ESP_LOGI(TAG,
                 "Water level returned to normal on GPIO %d: %s",
                 WATER_LEVEL_SENSOR_GPIO,
                 water_level_state_to_string(s_water_level_state));
    }
}

static uint16_t fan_percent_to_intensity(uint8_t percent)
{
    const uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();

    if (percent == 0) {
        return 0;
    }

    if (percent >= 100) {
        return MAX_FAN_INTENSITY;
    }

    uint32_t span = (uint32_t)MAX_FAN_INTENSITY - (uint32_t)minimum_fan_intensity;
    uint32_t duty = (uint32_t)minimum_fan_intensity + ((span * (uint32_t)percent + 50U) / 100U);
    if (duty > MAX_FAN_INTENSITY) {
        duty = MAX_FAN_INTENSITY;
    }

    return (uint16_t)duty;
}

static uint8_t fan_intensity_to_percent(uint16_t intensity)
{
    const uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();

    if (intensity == 0) {
        return 0;
    }

    if (intensity <= minimum_fan_intensity) {
        return 1;
    }

    if (intensity >= MAX_FAN_INTENSITY) {
        return 100;
    }

    uint32_t span = (uint32_t)MAX_FAN_INTENSITY - (uint32_t)minimum_fan_intensity;
    uint32_t adjusted = (uint32_t)intensity - (uint32_t)minimum_fan_intensity;
    uint32_t percent = (adjusted * 100U + (span / 2U)) / span;
    if (percent == 0U) {
        percent = 1U;
    }

    return (uint8_t)percent;
}

static esp_err_t remote_fan_send_line(const remote_fan_config_t *cfg, const char *line)
{
    if (cfg == NULL || line == NULL || cfg->host[0] == '\0' || cfg->port == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        return ESP_FAIL;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(cfg->port),
        .sin_addr.s_addr = inet_addr(cfg->host),
    };

    if (addr.sin_addr.s_addr == INADDR_NONE) {
        close(sock);
        return ESP_ERR_INVALID_ARG;
    }

    struct timeval tv = {
        .tv_sec = 2,
        .tv_usec = 0,
    };
    (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return ESP_FAIL;
    }

    const size_t len = strlen(line);
    if (send(sock, line, len, 0) < 0) {
        close(sock);
        return ESP_FAIL;
    }

    char reply[96];
    (void)recv(sock, reply, sizeof(reply) - 1, 0);
    close(sock);
    return ESP_OK;
}

static esp_err_t ensure_io_manager_nvs_ready(void)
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

static esp_err_t load_minimum_fan_intensity(void)
{
    if (s_minimum_fan_intensity_loaded) {
        return ESP_OK;
    }

    s_minimum_fan_intensity = DEFAULT_MINIMUM_FAN_INTENSITY;

    esp_err_t nvs_ready_err = ensure_io_manager_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(IO_MANAGER_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        s_minimum_fan_intensity_loaded = true;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    uint16_t stored_intensity = 0;
    err = nvs_get_u16(nvs_handle, IO_MANAGER_NVS_KEY_FAN_MIN, &stored_intensity);
    nvs_close(nvs_handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        s_minimum_fan_intensity_loaded = true;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    if (stored_intensity < MINIMUM_FAN_INTENSITY_MIN || stored_intensity > MINIMUM_FAN_INTENSITY_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    s_minimum_fan_intensity = stored_intensity;
    s_minimum_fan_intensity_loaded = true;
    return ESP_OK;
}

static esp_err_t save_minimum_fan_intensity(uint16_t intensity)
{
    esp_err_t nvs_ready_err = ensure_io_manager_nvs_ready();
    if (nvs_ready_err != ESP_OK) {
        return nvs_ready_err;
    }

    nvs_handle_t nvs_handle = 0;
    esp_err_t err = nvs_open(IO_MANAGER_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u16(nvs_handle, IO_MANAGER_NVS_KEY_FAN_MIN, intensity);
    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);
    return err;
}

static esp_err_t ensure_output_gpios_initialized(void)
{
    if (s_output_gpios_initialized) {
        return ESP_OK;
    }

    esp_err_t err = gpio_set_direction(LIGHT_CONTROL_GPIO, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) {
        return err;
    }

    err = gpio_set_direction(HEAT_CONTROL_GPIO, GPIO_MODE_OUTPUT);
    if (err != ESP_OK) {
        return err;
    }

    // Relay outputs are active-low in this hardware.
    err = gpio_set_level(LIGHT_CONTROL_GPIO, LIGHT_GPIO_LEVEL_OFF);
    if (err != ESP_OK) {
        return err;
    }
    light_status = false;

    err = gpio_set_level(HEAT_CONTROL_GPIO, HEAT_GPIO_LEVEL_OFF);
    if (err != ESP_OK) {
        return err;
    }

    if (is_valid_control_gpio(CO2_CONTROL_GPIO)) {
        err = gpio_set_direction(CO2_CONTROL_GPIO, GPIO_MODE_OUTPUT);
        if (err != ESP_OK) {
            return err;
        }
        err = gpio_set_level(CO2_CONTROL_GPIO, CO2_GPIO_LEVEL_OFF);
        if (err != ESP_OK) {
            return err;
        }
    }
    co2_status = false;

    if (is_valid_control_gpio(FILTER_CONTROL_GPIO)) {
        err = gpio_set_direction(FILTER_CONTROL_GPIO, GPIO_MODE_OUTPUT);
        if (err != ESP_OK) {
            return err;
        }
        err = gpio_set_level(FILTER_CONTROL_GPIO, FILTER_GPIO_LEVEL_OFF);
        if (err != ESP_OK) {
            return err;
        }
    }
    filter_status = true;

    if (is_valid_control_gpio(PUMP_CONTROL_GPIO)) {
        err = gpio_set_direction(PUMP_CONTROL_GPIO, GPIO_MODE_OUTPUT);
        if (err != ESP_OK) {
            return err;
        }
        err = gpio_set_level(PUMP_CONTROL_GPIO, PUMP_GPIO_LEVEL_OFF);
        if (err != ESP_OK) {
            return err;
        }
    } else {
        ESP_LOGW(TAG, "Pump GPIO is not configured for this target");
    }
    pump_status = false;

    s_output_gpios_initialized = true;
    return ESP_OK;
}


static void io_control_loop(void *arg);

esp_err_t io_manager_task_init()
{
    esp_err_t fan_config_err = load_minimum_fan_intensity();
    if (fan_config_err != ESP_OK) {
        ESP_LOGW(TAG,
                 "Failed to load minimum fan intensity from NVS, using default %u: %s",
                 (unsigned int)DEFAULT_MINIMUM_FAN_INTENSITY,
                 esp_err_to_name(fan_config_err));
        s_minimum_fan_intensity = DEFAULT_MINIMUM_FAN_INTENSITY;
        s_minimum_fan_intensity_loaded = true;
    }

    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize output GPIOs: %s", esp_err_to_name(init_err));
        return init_err;
    }

    init_err = init_user_buttons();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize user buttons: %s", esp_err_to_name(init_err));
        return init_err;
    }

    init_err = init_water_level_sensor();
    if (init_err != ESP_OK && init_err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGE(TAG, "Failed to initialize water level sensor: %s", esp_err_to_name(init_err));
        return init_err;
    }

    if (g_io_task_handle != NULL) {
        ESP_LOGW(TAG, "io manager task already initialized");
        return ESP_ERR_INVALID_STATE;
    }
    
    // Create and start the control task
    BaseType_t task_ret = xTaskCreate(
        io_control_loop,
        "io_manager_task",
        2048,  // Stack size
        NULL,
        5,     // Priority
        &g_io_task_handle
    );
    
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create IO manager task");
        return ESP_ERR_NO_MEM;
    }
    filter_control(true);
    return ESP_OK;
}



/**
 * Main IO control task loop
 */
static void io_control_loop(void *arg)
{
    // Configure LEDC timer
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,  // 8-bit resolution for finer control
        .freq_hz = 25000,  // 25 kHz - higher frequency reduces audible noise
        .clk_cfg = LEDC_AUTO_CLK
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    // Configure LEDC channel for fan
    ledc_channel_config_t fan_channel = {
        .gpio_num = FAN_GPIO_NUM,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0
    };
    ESP_ERROR_CHECK(ledc_channel_config(&fan_channel));
    
    ESP_LOGI(TAG, "Fan PWM initialized on GPIO %d (25kHz, 10-bit)", FAN_GPIO_NUM);
    
    //uint8_t log_counter = 0;
    while (1) {
        const int64_t now_us = esp_timer_get_time();
        const uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();
        sample_water_level_sensor();

        if (s_water_level_state != IO_WATER_LEVEL_UNKNOWN) {
            const bool should_pump_run =
                (s_water_level_state == IO_WATER_LEVEL_LOW) && !s_auto_top_off_stop_enabled;
            if (pump_status != should_pump_run) {
                ESP_LOGI(TAG,
                         "Pump auto control from water level %s: turning %s pump",
                         water_level_state_to_string(s_water_level_state),
                         should_pump_run ? "ON" : "OFF");
                pump_control(should_pump_run);
            }
        }

        if (s_water_level_state == IO_WATER_LEVEL_UNKNOWN && pump_status && s_pump_last_on_time_us > 0) {
            if ((now_us - s_pump_last_on_time_us) >= PUMP_MAX_CONTINUOUS_RUN_US) {
                ESP_LOGW(TAG,
                         "Pump safety timeout reached (max %lld s), forcing OFF",
                         (long long)(PUMP_MAX_CONTINUOUS_RUN_US / 1000000LL));
                pump_control(false);
            }

            if (s_pump_timed_off_deadline_us > 0 && now_us >= s_pump_timed_off_deadline_us) {
                ESP_LOGI(TAG, "Pump timed run reached deadline, turning OFF");
                pump_control(false);
            }
        }

        if(current_fan_intensity < minimum_fan_intensity){
            if(current_fan_intensity > 0){
                current_fan_intensity = minimum_fan_intensity;
            } else {
                current_fan_intensity = 0;
            }   
        }
        if(current_fan_intensity > MAX_FAN_INTENSITY) current_fan_intensity = MAX_FAN_INTENSITY;

        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, current_fan_intensity);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        vTaskDelay(LED_TASK_TICK_MS / portTICK_PERIOD_MS);
        /*
        if(log_counter++ >= 60){
                    ESP_LOGI(TAG, "Fan: %d", current_fan_intensity);
                    log_counter = 0;
        }
                    */
    }
    
    vTaskDelete(NULL);
}


void fan_speed_increase(void)
{
    const uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();
    remote_fan_config_t remote_cfg = {0};
    (void)remote_fan_config_get(&remote_cfg);
    if (remote_cfg.enabled) {
        uint8_t speed = fan_intensity_to_percent(current_fan_intensity);
        if (speed == 0) {
            speed = 30;
        } else if (speed < 100) {
            speed++;
        }

        char command[32];
        snprintf(command, sizeof(command), "FAN SPEED %u\n", (unsigned int)speed);
        esp_err_t send_err = remote_fan_send_line(&remote_cfg, command);
        if (send_err != ESP_OK) {
            ESP_LOGW(TAG,
                     "Failed to send remote fan command to %s:%u",
                     remote_cfg.host,
                     (unsigned int)remote_cfg.port);
            return;
        }

        current_fan_intensity = fan_percent_to_intensity(speed);
        return;
    }

    if (current_fan_intensity == 0) {
        // If fan is off, turn it on at minimum speed
        current_fan_intensity = minimum_fan_intensity;
        ESP_LOGI(TAG, "Fan turned on at minimum speed: %u", current_fan_intensity);
    } else if (current_fan_intensity < MAX_FAN_INTENSITY) {
        // Increase speed by 1
        current_fan_intensity++;
        ESP_LOGI(TAG, "Fan speed increased to: %u", current_fan_intensity);
    } else {
        ESP_LOGW(TAG, "Fan already at maximum speed: %u", current_fan_intensity);
    }
}

void fan_stop(void)
{
    remote_fan_config_t remote_cfg = {0};
    (void)remote_fan_config_get(&remote_cfg);
    if (remote_cfg.enabled) {
        esp_err_t send_err = remote_fan_send_line(&remote_cfg, "FAN OFF\n");
        if (send_err != ESP_OK) {
            ESP_LOGW(TAG,
                     "Failed to send remote fan OFF to %s:%u",
                     remote_cfg.host,
                     (unsigned int)remote_cfg.port);
            return;
        }

        current_fan_intensity = 0;
        return;
    }

    if (current_fan_intensity > 0) {
        current_fan_intensity = 0;
        ESP_LOGI(TAG, "Fan stopped");
    } else {
        //ESP_LOGW(TAG, "Fan is already stopped");
    }
}

bool is_fan_on(void)
{
    return current_fan_intensity > 0;
}

uint16_t get_fan_intensity(void)
{
    return current_fan_intensity;
}

uint16_t io_get_minimum_fan_intensity(void)
{
    esp_err_t err = load_minimum_fan_intensity();
    if (err != ESP_OK) {
        ESP_LOGW(TAG,
                 "Failed to read minimum fan intensity from NVS, using %u: %s",
                 (unsigned int)s_minimum_fan_intensity,
                 esp_err_to_name(err));
    }

    return s_minimum_fan_intensity;
}

esp_err_t io_set_minimum_fan_intensity(uint16_t intensity)
{
    if (intensity < MINIMUM_FAN_INTENSITY_MIN || intensity > MINIMUM_FAN_INTENSITY_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = save_minimum_fan_intensity(intensity);
    if (err != ESP_OK) {
        return err;
    }

    s_minimum_fan_intensity = intensity;
    s_minimum_fan_intensity_loaded = true;

    if (current_fan_intensity > 0 && current_fan_intensity < intensity) {
        current_fan_intensity = intensity;
    }

    return ESP_OK;
}

bool heater_status = false;

bool is_heater_on(void)
{
    return heater_status;
}

bool is_light_on(void)
{
    return light_status;
}



void light_control(bool on)
{
    if (on && blackout_protocol_is_active()) {
        ESP_LOGW(TAG, "Ignoring light ON request because blackout protocol is active");
        return;
    }

    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Light control GPIO init failed: %s", esp_err_to_name(init_err));
        return;
    }

    ESP_LOGI(TAG, "Light control: turning %s light", on ? "ON" : "OFF");
    light_status = on;
    gpio_set_level(LIGHT_CONTROL_GPIO, on ? LIGHT_GPIO_LEVEL_ON : LIGHT_GPIO_LEVEL_OFF);
}

void heat_control(bool on)
{
    const int64_t now_us = esp_timer_get_time();

    if (!on && heater_status && s_heater_last_on_time_us > 0 &&
        (now_us - s_heater_last_on_time_us) < HEATER_MIN_ON_TIME_US) {
        ESP_LOGW(TAG, "Ignoring heater OFF request until minimum ON time of 15 seconds has elapsed");
        return;
    }

    if (on && !heater_status) {
        s_heater_last_on_time_us = now_us;
    }

    heater_status = on;
    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Heat control GPIO init failed: %s", esp_err_to_name(init_err));
        return;
    }

    ESP_LOGI(TAG, "Heat control: turning %s heater", on ? "ON" : "OFF");
    gpio_set_level(HEAT_CONTROL_GPIO, on ? HEAT_GPIO_LEVEL_ON : HEAT_GPIO_LEVEL_OFF);
}

bool is_co2_on(void)
{
    return co2_status;
}

void co2_control(bool on)
{
    if (on && blackout_protocol_is_active()) {
        ESP_LOGW(TAG, "Ignoring CO2 ON request because blackout protocol is active");
        return;
    }

    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "CO2 control GPIO init failed: %s", esp_err_to_name(init_err));
        return;
    }

    if (!is_valid_control_gpio(CO2_CONTROL_GPIO)) {
        ESP_LOGW(TAG, "Ignoring CO2 control because GPIO is not configured");
        return;
    }

    ESP_LOGI(TAG, "CO2 control: turning %s CO2", on ? "ON" : "OFF");
    co2_status = on;
    gpio_set_level(CO2_CONTROL_GPIO, on ? CO2_GPIO_LEVEL_ON : CO2_GPIO_LEVEL_OFF);
}

bool is_filter_on(void)
{
    return filter_status;
}

bool is_pump_on(void)
{
    return pump_status;
}

void pump_control(bool on)
{
    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Pump control GPIO init failed: %s", esp_err_to_name(init_err));
        return;
    }

    if (!is_valid_control_gpio(PUMP_CONTROL_GPIO)) {
        ESP_LOGW(TAG, "Ignoring pump control because GPIO is not configured");
        return;
    }

    if (on && s_auto_top_off_stop_enabled) {
        ESP_LOGW(TAG, "Ignoring pump ON request because Stop Auto Top-Off is enabled");
        return;
    }

    if (on && !pump_status) {
        s_pump_last_on_time_us = esp_timer_get_time();
    }
    if (on) {
        /* Manual/scheduled ON should clear any prior timed-run deadline. */
        s_pump_timed_off_deadline_us = 0;
    }
    if (!on) {
        s_pump_last_on_time_us = 0;
        s_pump_timed_off_deadline_us = 0;
    }

    pump_status = on;
    ESP_LOGI(TAG, "Pump control: turning %s pump", on ? "ON" : "OFF");
    gpio_set_level(PUMP_CONTROL_GPIO, on ? PUMP_GPIO_LEVEL_ON : PUMP_GPIO_LEVEL_OFF);
}

esp_err_t pump_run_for_seconds(uint32_t seconds)
{
    if (seconds == 0 || seconds > 300U) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_auto_top_off_stop_enabled) {
        ESP_LOGW(TAG, "Ignoring timed pump run because Stop Auto Top-Off is enabled");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Pump timed run init failed: %s", esp_err_to_name(init_err));
        return init_err;
    }

    if (!is_valid_control_gpio(PUMP_CONTROL_GPIO)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    pump_control(true);

    const int64_t now_us = esp_timer_get_time();
    s_pump_timed_off_deadline_us = now_us + ((int64_t)seconds * 1000000LL);

    ESP_LOGI(TAG, "Pump timed run started for %lu seconds", (unsigned long)seconds);
    return ESP_OK;
}

void io_set_auto_top_off_stop_enabled(bool enabled)
{
    if (s_auto_top_off_stop_enabled == enabled) {
        return;
    }

    s_auto_top_off_stop_enabled = enabled;
    ESP_LOGI(TAG,
             "Stop Auto Top-Off is now %s",
             s_auto_top_off_stop_enabled ? "ENABLED" : "DISABLED");

    if (s_auto_top_off_stop_enabled && pump_status) {
        ESP_LOGI(TAG, "Turning pump OFF because Stop Auto Top-Off was enabled");
        pump_control(false);
    }
}

bool io_is_auto_top_off_stop_enabled(void)
{
    return s_auto_top_off_stop_enabled;
}

void filter_control(bool on)
{
    esp_err_t init_err = ensure_output_gpios_initialized();
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "Filter control GPIO init failed: %s", esp_err_to_name(init_err));
        return;
    }

    if (!is_valid_control_gpio(FILTER_CONTROL_GPIO)) {
        ESP_LOGW(TAG, "Ignoring filter control because GPIO is not configured");
        return;
    }

    ESP_LOGI(TAG, "Filter control: turning %s filter", on ? "ON" : "OFF");
    filter_status = on;
    gpio_set_level(FILTER_CONTROL_GPIO, on ? FILTER_GPIO_LEVEL_ON : FILTER_GPIO_LEVEL_OFF);
}

bool io_button_is_pressed(io_button_id_t button_id)
{
    if (button_id < IO_BUTTON_SW_1 || button_id >= IO_BUTTON_COUNT) {
        return false;
    }

    return (s_user_buttons_state & (1U << button_id)) != 0;
}

uint8_t io_buttons_get_state_mask(void)
{
    return s_user_buttons_state;
}

io_water_level_state_t io_get_water_level_state(void)
{
    ESP_LOGI(TAG,
             "Water level read from GPIO %d: %s",
             WATER_LEVEL_SENSOR_GPIO,
             water_level_state_to_string(s_water_level_state));
    return s_water_level_state;
}

bool io_is_water_level_normal(void)
{
    return s_water_level_state == IO_WATER_LEVEL_HIGH;
}

const char *io_get_water_level_label(void)
{
    return water_level_state_to_string(s_water_level_state);
}

static esp_err_t init_user_buttons(void)
{
#if CONFIG_IDF_TARGET_ESP32
    static const gpio_num_t button_gpios[IO_BUTTON_COUNT] = {
        SW_1_GPIO, /* sw_1 -> GPIO16 */
        SW_2_GPIO, /* sw_2 -> GPIO17 */
        SW_3_GPIO, /* sw_3 -> GPIO18 */
        SW_4_GPIO  /* sw_4 -> GPIO19 */
    };

    if (s_user_buttons_task_handle != NULL) {
        return ESP_OK;
    }

    uint64_t pin_mask = 0;
    for (size_t i = 0; i < IO_BUTTON_COUNT; i++) {
        pin_mask |= (1ULL << button_gpios[i]);
    }

    gpio_config_t io_conf = {
        .pin_bit_mask = pin_mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t initial_state = 0;
    for (size_t i = 0; i < IO_BUTTON_COUNT; i++) {
        if (gpio_get_level(button_gpios[i]) == 0) {
            initial_state |= (1U << i);
        }
    }
    s_user_buttons_state = initial_state;

    BaseType_t task_ret = xTaskCreate(user_buttons_task,
                                      "user_buttons",
                                      2048,
                                      NULL,
                                      4,
                                      &s_user_buttons_task_handle);
    if (task_ret != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG,
             "User buttons initialized: sw_1=GPIO%d sw_2=GPIO%d sw_3=GPIO%d sw_4=GPIO%d",
             SW_1_GPIO,
             SW_2_GPIO,
             SW_3_GPIO,
             SW_4_GPIO);
    return ESP_OK;
#else
    return ESP_OK;
#endif
}

static void user_buttons_task(void *arg)
{
    (void)arg;

#if CONFIG_IDF_TARGET_ESP32
    static const gpio_num_t button_gpios[IO_BUTTON_COUNT] = {
        SW_1_GPIO,
        SW_2_GPIO,
        SW_3_GPIO,
        SW_4_GPIO
    };
    static const char *button_names[IO_BUTTON_COUNT] = {
        "sw_1",
        "sw_2",
        "sw_3",
        "sw_4"
    };
    const TickType_t poll_ticks = pdMS_TO_TICKS(10);
    const uint8_t debounce_samples = 3;

    bool stable_pressed[IO_BUTTON_COUNT] = {0};
    bool candidate_pressed[IO_BUTTON_COUNT] = {0};
    uint8_t stable_count[IO_BUTTON_COUNT] = {0};

    for (size_t i = 0; i < IO_BUTTON_COUNT; i++) {
        bool is_pressed = ((s_user_buttons_state & (1U << i)) != 0);
        stable_pressed[i] = is_pressed;
        candidate_pressed[i] = is_pressed;
    }

    while (true) {
        for (size_t i = 0; i < IO_BUTTON_COUNT; i++) {
            bool raw_pressed = (gpio_get_level(button_gpios[i]) == 0);

            if (raw_pressed != candidate_pressed[i]) {
                candidate_pressed[i] = raw_pressed;
                stable_count[i] = 0;
                continue;
            }

            if (stable_count[i] < debounce_samples) {
                stable_count[i]++;
            }

            if (stable_count[i] == debounce_samples &&
                stable_pressed[i] != candidate_pressed[i]) {
                stable_pressed[i] = candidate_pressed[i];
                if (stable_pressed[i]) {
                    s_user_buttons_state |= (1U << i);
                } else {
                    s_user_buttons_state &= (uint8_t)~(1U << i);
                }

                ESP_LOGI(TAG,
                         "%s (%d) %s",
                         button_names[i],
                         button_gpios[i],
                         stable_pressed[i] ? "pressed" : "released");
            }
        }

        vTaskDelay(poll_ticks);
    }
#else
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif
}

/* ---- Filter feeding button (GPIO 32) ---------------------------------- */

static TaskHandle_t s_filter_pause_task_handle = NULL;

static void IRAM_ATTR button_isr_handler(void *arg)
{
    BaseType_t higher_prio_woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_filter_pause_task_handle, &higher_prio_woken);
    portYIELD_FROM_ISR(higher_prio_woken);
}

static void filter_pause_task(void *arg)
{
    (void)arg;

    while (true) {
        /* Block until the ISR notifies us (button pressed). */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        /* Debounce press: wait and confirm pin is low. */
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(BUTTON_GPIO) != 0) {
            continue;
        }

        /* Wait for release and debounce it before running the timed pause. */
        while (gpio_get_level(BUTTON_GPIO) == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(BUTTON_GPIO) != 1) {
            continue;
        }

        ESP_LOGI(TAG, "Button released: turning filter OFF for %d s",
             FILTER_BUTTON_OFF_SECONDS);
        filter_control(false);

        vTaskDelay(pdMS_TO_TICKS(FILTER_BUTTON_OFF_SECONDS * 1000UL));

        /* Discard any notifications that arrived during the active window. */
        ulTaskNotifyTake(pdTRUE, 0);

        filter_control(true);
        ESP_LOGI(TAG, "Filter timed pause ended: filter turned ON");
    }
}

void filter_pause_init(void)
{
    if (!is_valid_control_gpio(BUTTON_GPIO)) {
        ESP_LOGW(TAG, "Filter pause button is not configured for this target");
        return;
    }

    uint64_t button_mask = (1ULL << (uint32_t)BUTTON_GPIO);
    gpio_config_t io_conf = {
        .pin_bit_mask = button_mask,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,  /* fires on press (pull-up: idle=HIGH) */
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    xTaskCreate(filter_pause_task, "filter_pause", 2048, NULL, 4,
                &s_filter_pause_task_handle);

    /* Install ISR service; ESP_ERR_INVALID_STATE means already installed — ignore it. */
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_GPIO, button_isr_handler, NULL));

    ESP_LOGI(TAG, "Filter feeding button initialized on GPIO %d (%d s OFF time)",
             BUTTON_GPIO, FILTER_BUTTON_OFF_SECONDS);
}
