#include "web_server.h"
#include "aquarium_log.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ds18b20.h"
#include "esp_temperature_control.h"
#include "esp_timesync_scheduler.h"
#include "io_manager.h"
#include "blackout_protocol.h"
#include "light_control_mode.h"
#include "remote_fan_config.h"
#include "sensor_roles.h"
#include "web_style.h"

#include <limits.h>
#include <time.h>

static const char *TAG = "web_server";

#define WEB_MAX_DS18B20_SENSORS 8

static bool is_valid_ds18b20_temperature(float value)
{
    return value >= -55.0f && value <= 125.0f;
}

static bool parse_positive_int(const char *text, int *value)
{
    if (text == NULL || value == NULL) {
        return false;
    }

    char *end_ptr = NULL;
    long parsed_value = strtol(text, &end_ptr, 10);
    if (end_ptr == text || *end_ptr != '\0' || parsed_value < 0 || parsed_value > INT_MAX) {
        return false;
    }

    *value = (int)parsed_value;
    return true;
}

static void build_sensor_options_html(char *buffer, size_t buffer_size, int selected_index)
{
    if (buffer == NULL || buffer_size == 0) {
        return;
    }

    buffer[0] = '\0';

    int detected_count = esp_ds18b20_get_device_count();
    if (detected_count <= 0) {
        detected_count = 1;
    }

    if (detected_count > WEB_MAX_DS18B20_SENSORS) {
        detected_count = WEB_MAX_DS18B20_SENSORS;
    }

    size_t offset = 0;
    for (int i = 0; i < detected_count; ++i) {
        const float reading = esp_ds18b20_get_readings(i);
        char reading_text[24] = "No data";
        if (is_valid_ds18b20_temperature(reading)) {
            snprintf(reading_text, sizeof(reading_text), "%.1f C", reading);
        }

        const int written = snprintf(buffer + offset,
                                     buffer_size - offset,
                                     "<option value='%d'%s>Sensor %d (%s)</option>",
                                     i,
                                     (i == selected_index) ? " selected" : "",
                                     i,
                                     reading_text);
        if (written < 0 || (size_t)written >= (buffer_size - offset)) {
            break;
        }
        offset += (size_t)written;
    }
}

static void set_default_daily_task(esp_task_scheduler_t *task,
                                   uint8_t hour,
                                   uint8_t minute,
                                   uint8_t second,
                                   uint8_t enabled)
{
    if (task == NULL) {
        return;
    }

    *task = (esp_task_scheduler_t){
        .version = ESP_TASK_SCHEDULER_VERSION,
        .enabled = enabled,
        .repeat = ESP_TASK_SCHEDULE_DAILY,
        .hour = hour,
        .minute = minute,
        .second = second,
        .day_of_week = 0,
        .day_of_month = 1,
    };
}

static void set_default_light_task(esp_task_scheduler_t *task, uint8_t hour, uint8_t minute)
{
    set_default_daily_task(task, hour, minute, 0, 1);
}

static bool parse_hhmm(const char *text, uint8_t *hour, uint8_t *minute)
{
    if (text == NULL || hour == NULL || minute == NULL) {
        return false;
    }

    unsigned int h = 0;
    unsigned int m = 0;
    if (sscanf(text, "%u:%u", &h, &m) != 2) {
        return false;
    }

    if (h > 23U || m > 59U) {
        return false;
    }

    *hour = (uint8_t)h;
    *minute = (uint8_t)m;
    return true;
}

static void url_decode(char *dst, const char *src)
{
    char a;
    char b;

    while (*src) {
        if ((*src == '%') &&
            ((a = src[1]) && (b = src[2])) &&
            isxdigit((unsigned char)a) &&
            isxdigit((unsigned char)b)) {
            if (a >= 'a') {
                a -= 32;
            }
            if (a >= 'A') {
                a -= ('A' - 10);
            } else {
                a -= '0';
            }

            if (b >= 'a') {
                b -= 32;
            }
            if (b >= 'A') {
                b -= ('A' - 10);
            } else {
                b -= '0';
            }

            *dst++ = (char)(16 * a + b);
            src += 3;
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
        } else {
            *dst++ = *src++;
        }
    }

    *dst = '\0';
}

static bool extract_form_value(const char *body, const char *key, char *value, size_t value_size)
{
    if (body == NULL || key == NULL || value == NULL || value_size == 0) {
        return false;
    }

    char pattern[32];
    snprintf(pattern, sizeof(pattern), "%s=", key);

    char *value_pos = strstr(body, pattern);
    if (value_pos == NULL) {
        value[0] = '\0';
        return false;
    }

    value_pos += strlen(pattern);
    char *end = strchr(value_pos, '&');
    size_t len = end != NULL ? (size_t)(end - value_pos) : strlen(value_pos);
    if (len >= value_size) {
        len = value_size - 1;
    }

    memcpy(value, value_pos, len);
    value[len] = '\0';
    url_decode(value, value);
    return true;
}

static esp_err_t drain_request_body(httpd_req_t *req)
{
    if (req == NULL || req->content_len <= 0) {
        return ESP_OK;
    }

    char scratch[64];
    int remaining = req->content_len;
    while (remaining > 0) {
        const int to_read = remaining > (int)sizeof(scratch) ? (int)sizeof(scratch) : remaining;
        const int ret = httpd_req_recv(req, scratch, to_read);
        if (ret <= 0) {
            return ESP_FAIL;
        }
        remaining -= ret;
    }

    return ESP_OK;
}

static esp_err_t temperature_get_handler(httpd_req_t *req)
{
    char json[160];
    const float current_temperature = esp_temperature_control_get_current_temperature();
    float ambient_temperature = sensor_roles_read_ambient_temperature();
    const io_water_level_state_t water_level_state = io_get_water_level_state();

    if (!is_valid_ds18b20_temperature(ambient_temperature)) {
        ambient_temperature = current_temperature;
    }

    snprintf(json,
             sizeof(json),
             "{\"temperature\":%.2f,\"ambient_temperature\":%.2f,\"water_level\":\"%s\",\"water_level_normal\":%d}",
             current_temperature,
             ambient_temperature,
             io_get_water_level_label(),
             water_level_state == IO_WATER_LEVEL_HIGH ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t style_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css");
    return httpd_resp_send(req, WEB_STYLE_CSS, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    /* Keep headroom for long sensor option labels and status text rendered in one buffer. */
    const size_t html_capacity = 11500;
    char *html = malloc(html_capacity);
    char aquarium_sensor_options[640];
    char ambient_sensor_options[640];
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const float current_temperature = esp_temperature_control_get_current_temperature();
    float ambient_temperature = sensor_roles_read_ambient_temperature();
    const float min_temperature = esp_temperature_control_get_min_temperature();
    const float max_temperature = esp_temperature_control_get_max_temperature();
    const uint32_t log_interval_seconds = aquarium_log_get_interval_seconds();
    const uint32_t aquarium_id = aquarium_log_get_aquarium_id();
    const uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();
    const int aquarium_sensor_index = sensor_roles_get_aquarium_sensor_index();
    const int ambient_sensor_index = sensor_roles_get_ambient_sensor_index();
    const int detected_sensor_count = esp_ds18b20_get_device_count();
    remote_fan_config_t remote_fan_cfg = {0};
    const light_control_source_t light_source = light_control_mode_get();
    const bool is_socket_source = (light_source == LIGHT_CONTROL_SOURCE_SOCKET);
    const bool blackout_active = blackout_protocol_is_active();
    const bool auto_top_off_stop_enabled = io_is_auto_top_off_stop_enabled();
    const time_t blackout_end_time = blackout_protocol_get_end_time();
    const io_water_level_state_t water_level_state = io_get_water_level_state();
    char blackout_status[80] = "Inactive";
    char water_level_status[64] = "UNKNOWN";
    esp_task_scheduler_t light_on_task;
    esp_task_scheduler_t light_off_task;
    esp_task_scheduler_t co2_on_task;
    esp_task_scheduler_t co2_off_task;

    if (html == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    if (!is_valid_ds18b20_temperature(ambient_temperature)) {
        ambient_temperature = current_temperature;
    }

    (void)remote_fan_config_get(&remote_fan_cfg);

    build_sensor_options_html(aquarium_sensor_options,
                              sizeof(aquarium_sensor_options),
                              aquarium_sensor_index);
    build_sensor_options_html(ambient_sensor_options,
                              sizeof(ambient_sensor_options),
                              ambient_sensor_index);

    set_default_light_task(&light_on_task, 12, 0);
    set_default_light_task(&light_off_task, 19, 30);
    set_default_light_task(&co2_on_task, 8, 0);
    set_default_light_task(&co2_off_task, 20, 0);

    esp_task_scheduler_t loaded_task;
    if (esp_task_scheduler_load("light_on", &loaded_task) == ESP_OK) {
        light_on_task = loaded_task;
    }
    if (esp_task_scheduler_load("light_off", &loaded_task) == ESP_OK) {
        light_off_task = loaded_task;
    }
    if (esp_task_scheduler_load("co2_on", &loaded_task) == ESP_OK) {
        co2_on_task = loaded_task;
    }
    if (esp_task_scheduler_load("co2_off", &loaded_task) == ESP_OK) {
        co2_off_task = loaded_task;
    }

    if (blackout_active) {
        struct tm blackout_end_local = {0};
        if (blackout_end_time > 0 && localtime_r(&blackout_end_time, &blackout_end_local) != NULL) {
            snprintf(blackout_status,
                     sizeof(blackout_status),
                     "Active until %04d-%02d-%02d %02d:%02d",
                     blackout_end_local.tm_year + 1900,
                     blackout_end_local.tm_mon + 1,
                     blackout_end_local.tm_mday,
                     blackout_end_local.tm_hour,
                     blackout_end_local.tm_min);
        } else {
            snprintf(blackout_status, sizeof(blackout_status), "Active");
        }
    }

    if (water_level_state == IO_WATER_LEVEL_LOW) {
        snprintf(water_level_status, sizeof(water_level_status), "%s (outside normal range)", io_get_water_level_label());
    } else {
        snprintf(water_level_status, sizeof(water_level_status), "%s", io_get_water_level_label());
    }

    snprintf(html,
             html_capacity,
             "<!DOCTYPE html>"
             "<html lang='en'>"
             "<head>"
             "<meta charset='utf-8'>"
             "<meta name='viewport' content='width=device-width, initial-scale=1'>"
             "<title>Aquarium Control</title>"
             "<link rel='stylesheet' href='/style.css'>"
             "</head>"
             "<body>"
             "<main class='panel'>"
             "<h1>Aquarium Control Panel</h1>"
              "<p class='subtitle'>Configure schedule and temperature ranges in one place.</p>"
              "<p class='subtitle'>Light source: %s</p>"
              "<p class='subtitle'>Blackout protocol: %s</p>"
              "<p class='subtitle'>Auto Top-Off stop: %s</p>"
              "<p class='subtitle'>Water level sensor (GPIO 33): <span id='water-level'>%s</span></p>"
              "<p class='subtitle'>Firmware version: %s</p>"
              "<p class='subtitle'>Detected DS18B20 sensors: %d</p>"
             "<p class='temp-chip'>Current temperature: <span id='current-temp'>%.1f</span> C</p>"
             "<p class='temp-chip'>Ambient temperature: <span id='ambient-temp'>%.1f</span> C</p>"
             "<form method='POST' action='/light-toggle'>"
             "<button type='submit'%s>%s</button>"
             "</form>"
             "<form method='POST' action='/heat-toggle'>"
             "<button type='submit'>%s</button>"
             "</form>"
             "<form method='POST' action='/co2-toggle'>"
             "<button type='submit'>%s</button>"
             "</form>"
              "<form method='POST' action='/filter-toggle'>"
              "<button type='submit'>%s</button>"
              "</form>"
              "<form method='POST' action='/blackout-activate'>"
              "<button type='submit'>%s</button>"
              "</form>"
              "<form method='POST' action='/blackout-abort'>"
              "<button type='submit'%s>Abort Blackout</button>"
              "</form>"
              "<form method='POST' action='/auto-top-off-stop-toggle'>"
              "<button type='submit'>%s</button>"
              "</form>"
              "<form method='POST' action='/save'>"
             "<div class='grid'>"
             "<div>"
             "<label for='light_source'>Light control source</label>"
             "<select id='light_source' name='light_source'>"
             "<option value='schedule'%s>Schedule + GPIO control</option>"
             "<option value='socket'%s>Socket data control</option>"
             "</select>"
             "</div>"
             "</div>"
             "<div class='grid'>"
             "<div>"
             "<label for='light_on'>Light ON time</label>"
             "<input id='light_on' name='light_on' type='time' value='%02u:%02u' />"
             "</div>"
             "<div>"
             "<label for='light_off'>Light OFF time</label>"
             "<input id='light_off' name='light_off' type='time' value='%02u:%02u' />"
             "</div>"
             "</div>"
             "<div class='grid'>"
             "<div>"
             "<label for='co2_on'>CO2 ON time</label>"
             "<input id='co2_on' name='co2_on' type='time' value='%02u:%02u' />"
             "</div>"
             "<div>"
             "<label for='co2_off'>CO2 OFF time</label>"
             "<input id='co2_off' name='co2_off' type='time' value='%02u:%02u' />"
             "</div>"
             "</div>"
             "<div class='grid'>"
             "<div>"
             "<label for='min_temp'>Min temperature (C)</label>"
             "<input id='min_temp' name='min_temp' type='number' step='0.1' value='%.1f' />"
             "</div>"
             "<div>"
             "<label for='max_temp'>Max temperature (C)</label>"
             "<input id='max_temp' name='max_temp' type='number' step='0.1' value='%.1f' />"
             "</div>"
             "</div>"
             "<div class='grid'>"
             "<div>"
             "<label for='aquarium_sensor'>Aquarium sensor</label>"
             "<select id='aquarium_sensor' name='aquarium_sensor'>%s</select>"
             "</div>"
             "<div>"
             "<label for='ambient_sensor'>Ambient sensor</label>"
             "<select id='ambient_sensor' name='ambient_sensor'>%s</select>"
             "</div>"
             "</div>"
             "<div>"
             "<label for='log_interval'>Log send interval (seconds)</label>"
             "<input id='log_interval' name='log_interval' type='number' min='10' max='86400' step='1' value='%lu' />"
             "</div>"
             "<div>"
             "<label for='aquarium_id'>Aquarium ID</label>"
             "<input id='aquarium_id' name='aquarium_id' type='number' min='1' max='9999' step='1' value='%lu' />"
             "</div>"
             "<div class='grid'>"
             "<div>"
             "<label for='remote_fan_mode'>Fan control mode</label>"
             "<select id='remote_fan_mode' name='remote_fan_mode'>"
             "<option value='local'%s>Local fan (GPIO/PWM)</option>"
             "<option value='remote'%s>Remote fan (socket command)</option>"
             "</select>"
             "</div>"
             "<div>"
             "<label for='remote_fan_port'>Remote fan port</label>"
             "<input id='remote_fan_port' name='remote_fan_port' type='number' min='1' max='65535' step='1' value='%u' />"
             "</div>"
             "</div>"
             "<div>"
             "<label for='remote_fan_host'>Remote fan host/IP</label>"
             "<input id='remote_fan_host' name='remote_fan_host' type='text' maxlength='63' placeholder='192.168.1.50' value='%s' />"
             "</div>"
             "<div>"
             "<label for='minimum_fan_intensity'>Minimum local fan intensity</label>"
             "<input id='minimum_fan_intensity' name='minimum_fan_intensity' type='number' min='1' max='999' step='1' value='%u' />"
             "</div>"
             "<button type='submit'>Save Settings</button>"
             "</form>"
             "<script>"
             "async function refreshTemperature(){"
             "try{"
             "const response=await fetch('/temperature',{cache:'no-store'});"
             "if(!response.ok){return;}"
             "const data=await response.json();"
             "if(typeof data.temperature==='number'){"
             "document.getElementById('current-temp').textContent=data.temperature.toFixed(1);"
             "}"
             "if(typeof data.ambient_temperature==='number'){"
             "document.getElementById('ambient-temp').textContent=data.ambient_temperature.toFixed(1);"
             "}"
             "if(typeof data.water_level==='string'){"
             "const levelText=data.water_level_normal?data.water_level:data.water_level+' (outside normal range)';"
             "document.getElementById('water-level').textContent=levelText;"
             "}"
             "}catch(e){}"
             "}"
             "setInterval(refreshTemperature,2000);"
             "</script>"
             "</main>"
             "</body></html>",
             is_socket_source ? "Socket data control" : "Schedule + GPIO control",
             blackout_status,
             auto_top_off_stop_enabled ? "ENABLED" : "DISABLED",
             water_level_status,
             app_desc->version,
             detected_sensor_count,
             current_temperature,
             ambient_temperature,
             is_socket_source ? " disabled" : "",
             is_socket_source ? "Light controlled by socket" : (is_light_on() ? "Turn Light OFF" : "Turn Light ON"),
             is_heater_on() ? "Turn Heater OFF" : "Turn Heater ON",
             is_co2_on() ? "Turn CO2 OFF" : "Turn CO2 ON",
             is_filter_on() ? "Turn Filter OFF" : "Turn Filter ON",
             blackout_active ? "Extend Blackout (96h)" : "Start Blackout (96h)",
             blackout_active ? "" : " disabled",
             auto_top_off_stop_enabled ? "Allow Auto Top-Off" : "Stop Auto Top-Off",
             is_socket_source ? "" : " selected",
             is_socket_source ? " selected" : "",
             (unsigned int)light_on_task.hour,
             (unsigned int)light_on_task.minute,
             (unsigned int)light_off_task.hour,
             (unsigned int)light_off_task.minute,
             (unsigned int)co2_on_task.hour,
             (unsigned int)co2_on_task.minute,
             (unsigned int)co2_off_task.hour,
             (unsigned int)co2_off_task.minute,
             min_temperature,
             max_temperature,
             aquarium_sensor_options,
             ambient_sensor_options,
             (unsigned long)log_interval_seconds,
             (unsigned long)aquarium_id,
             remote_fan_cfg.enabled ? "" : " selected",
             remote_fan_cfg.enabled ? " selected" : "",
             (unsigned int)remote_fan_cfg.port,
             remote_fan_cfg.host,
             (unsigned int)minimum_fan_intensity);

    httpd_resp_set_type(req, "text/html");
    esp_err_t err = httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return err;
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    char buf[1024];
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        return ESP_FAIL;
    }
    buf[ret] = '\0';

    char light_on_text[8] = {0};
    char light_off_text[8] = {0};
    char co2_on_text[8] = {0};
    char co2_off_text[8] = {0};
    char min_temperature_text[16] = {0};
    char max_temperature_text[16] = {0};
    char log_interval_text[16] = {0};
    char aquarium_id_text[8] = {0};
    char aquarium_sensor_text[8] = {0};
    char ambient_sensor_text[8] = {0};
    char light_source_text[16] = {0};
    char remote_fan_mode_text[16] = {0};
    char remote_fan_host_text[64] = {0};
    char remote_fan_port_text[8] = {0};
    char minimum_fan_intensity_text[8] = {0};
    bool has_light_on = false;
    bool has_light_off = false;
    bool has_co2_on = false;
    bool has_co2_off = false;
    bool has_min_temperature = false;
    bool has_max_temperature = false;
    bool has_log_interval = false;
    bool has_aquarium_id = false;
    bool has_aquarium_sensor = false;
    bool has_ambient_sensor = false;
    bool has_light_source = false;
    bool has_remote_fan_mode = false;
    bool has_remote_fan_host = false;
    bool has_remote_fan_port = false;
    bool has_minimum_fan_intensity = false;
    uint8_t light_on_hour = 0;
    uint8_t light_on_minute = 0;
    uint8_t light_off_hour = 0;
    uint8_t light_off_minute = 0;
    uint8_t co2_on_hour = 0;
    uint8_t co2_on_minute = 0;
    uint8_t co2_off_hour = 0;
    uint8_t co2_off_minute = 0;
    float min_temperature = 0.0f;
    float max_temperature = 0.0f;
    uint32_t log_interval_seconds = aquarium_log_get_interval_seconds();
    uint32_t new_aquarium_id = aquarium_log_get_aquarium_id();
    uint16_t minimum_fan_intensity = io_get_minimum_fan_intensity();
    int aquarium_sensor_index = sensor_roles_get_aquarium_sensor_index();
    int ambient_sensor_index = sensor_roles_get_ambient_sensor_index();
    light_control_source_t next_light_source = light_control_mode_get();
    remote_fan_config_t remote_fan_cfg = {0};

    (void)remote_fan_config_get(&remote_fan_cfg);

    if (extract_form_value(buf, "light_on", light_on_text, sizeof(light_on_text))) {
        has_light_on = true;
    }

    if (extract_form_value(buf, "light_off", light_off_text, sizeof(light_off_text))) {
        has_light_off = true;
    }

    if (extract_form_value(buf, "co2_on", co2_on_text, sizeof(co2_on_text))) {
        has_co2_on = true;
    }

    if (extract_form_value(buf, "co2_off", co2_off_text, sizeof(co2_off_text))) {
        has_co2_off = true;
    }

    if (has_co2_on != has_co2_off) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>CO2 ON and OFF time must be submitted together</h3><a href='/'>Back</a></body></html>");
        return ESP_ERR_INVALID_ARG;
    }

    if (has_co2_on && has_co2_off) {
        if (!parse_hhmm(co2_on_text, &co2_on_hour, &co2_on_minute) ||
            !parse_hhmm(co2_off_text, &co2_off_hour, &co2_off_minute)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid CO2 schedule time format</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (has_light_on != has_light_off) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Light ON and OFF time must be submitted together</h3><a href='/'>Back</a></body></html>");
        return ESP_ERR_INVALID_ARG;
    }

    if (has_light_on && has_light_off) {
        if (!parse_hhmm(light_on_text, &light_on_hour, &light_on_minute) ||
            !parse_hhmm(light_off_text, &light_off_hour, &light_off_minute)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid light schedule time format</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (extract_form_value(buf, "min_temp", min_temperature_text, sizeof(min_temperature_text))) {
        min_temperature = strtof(min_temperature_text, NULL);
        has_min_temperature = true;
    }

    if (extract_form_value(buf, "max_temp", max_temperature_text, sizeof(max_temperature_text))) {
        max_temperature = strtof(max_temperature_text, NULL);
        has_max_temperature = true;
    }

    if (extract_form_value(buf, "log_interval", log_interval_text, sizeof(log_interval_text))) {
        char *end_ptr = NULL;
        unsigned long parsed_interval = strtoul(log_interval_text, &end_ptr, 10);
        if (end_ptr == log_interval_text || *end_ptr != '\0') {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid log interval</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }

        log_interval_seconds = (uint32_t)parsed_interval;
        has_log_interval = true;
    }

    if (extract_form_value(buf, "aquarium_id", aquarium_id_text, sizeof(aquarium_id_text))) {
        char *end_ptr = NULL;
        unsigned long parsed_id = strtoul(aquarium_id_text, &end_ptr, 10);
        if (end_ptr == aquarium_id_text || *end_ptr != '\0') {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid aquarium ID</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        new_aquarium_id = (uint32_t)parsed_id;
        has_aquarium_id = true;
    }

    if (extract_form_value(buf, "aquarium_sensor", aquarium_sensor_text, sizeof(aquarium_sensor_text))) {
        if (!parse_positive_int(aquarium_sensor_text, &aquarium_sensor_index)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid aquarium sensor index</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        has_aquarium_sensor = true;
    }

    if (extract_form_value(buf, "ambient_sensor", ambient_sensor_text, sizeof(ambient_sensor_text))) {
        if (!parse_positive_int(ambient_sensor_text, &ambient_sensor_index)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid ambient sensor index</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        has_ambient_sensor = true;
    }

    if (extract_form_value(buf, "light_source", light_source_text, sizeof(light_source_text))) {
        if (strcmp(light_source_text, "schedule") == 0) {
            next_light_source = LIGHT_CONTROL_SOURCE_SCHEDULE_GPIO;
        } else if (strcmp(light_source_text, "socket") == 0) {
            next_light_source = LIGHT_CONTROL_SOURCE_SOCKET;
        } else {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid light control source</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        has_light_source = true;
    }

    if (extract_form_value(buf, "remote_fan_mode", remote_fan_mode_text, sizeof(remote_fan_mode_text))) {
        if (strcmp(remote_fan_mode_text, "local") == 0) {
            remote_fan_cfg.enabled = false;
        } else if (strcmp(remote_fan_mode_text, "remote") == 0) {
            remote_fan_cfg.enabled = true;
        } else {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid fan control mode</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        has_remote_fan_mode = true;
    }

    if (extract_form_value(buf, "remote_fan_host", remote_fan_host_text, sizeof(remote_fan_host_text))) {
        has_remote_fan_host = true;
    }

    if (extract_form_value(buf, "remote_fan_port", remote_fan_port_text, sizeof(remote_fan_port_text))) {
        char *end_ptr = NULL;
        unsigned long parsed_port = strtoul(remote_fan_port_text, &end_ptr, 10);
        if (end_ptr == remote_fan_port_text || *end_ptr != '\0' || parsed_port == 0 || parsed_port > 65535UL) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid remote fan port</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        remote_fan_cfg.port = (uint16_t)parsed_port;
        has_remote_fan_port = true;
    }

    if (extract_form_value(buf, "minimum_fan_intensity", minimum_fan_intensity_text, sizeof(minimum_fan_intensity_text))) {
        int parsed_minimum_fan_intensity = 0;
        if (!parse_positive_int(minimum_fan_intensity_text, &parsed_minimum_fan_intensity) ||
            parsed_minimum_fan_intensity < MINIMUM_FAN_INTENSITY_MIN ||
            parsed_minimum_fan_intensity > MINIMUM_FAN_INTENSITY_MAX) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Minimum fan intensity must be between 1 and 999</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
        minimum_fan_intensity = (uint16_t)parsed_minimum_fan_intensity;
        has_minimum_fan_intensity = true;
    }

    if (has_remote_fan_host) {
        snprintf(remote_fan_cfg.host, sizeof(remote_fan_cfg.host), "%s", remote_fan_host_text);
    }

    if (remote_fan_cfg.enabled && remote_fan_cfg.host[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Remote fan host is required in remote mode</h3><a href='/'>Back</a></body></html>");
        return ESP_ERR_INVALID_ARG;
    }

    if (has_aquarium_sensor != has_ambient_sensor) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Aquarium and ambient sensor must be submitted together</h3><a href='/'>Back</a></body></html>");
        return ESP_ERR_INVALID_ARG;
    }

    if (has_aquarium_sensor && has_ambient_sensor) {
        const int sensor_count = esp_ds18b20_get_device_count();
        if (sensor_count > 0 &&
            (aquarium_sensor_index >= sensor_count || ambient_sensor_index >= sensor_count)) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Selected sensor index is not connected</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }

        if (sensor_count >= 2 && aquarium_sensor_index == ambient_sensor_index) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Aquarium and ambient sensor must be different</h3><a href='/'>Back</a></body></html>");
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (has_min_temperature != has_max_temperature) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Min and max temperature must be submitted together</h3><a href='/'>Back</a></body></html>");
        return ESP_ERR_INVALID_ARG;
    }

    if (has_min_temperature && has_max_temperature) {
        esp_err_t set_err = esp_temperature_control_set_thresholds(min_temperature, max_temperature);
        if (set_err != ESP_OK) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Invalid temperature range</h3><a href='/'>Back</a></body></html>");
            return set_err;
        }
    }

    if (has_log_interval) {
        esp_err_t interval_err = aquarium_log_set_interval_seconds(log_interval_seconds);
        if (interval_err != ESP_OK) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Log interval must be between 10 and 86400 seconds</h3><a href='/'>Back</a></body></html>");
            return interval_err;
        }
    }

    if (has_aquarium_id) {
        esp_err_t id_err = aquarium_log_set_aquarium_id(new_aquarium_id);
        if (id_err != ESP_OK) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Aquarium ID must be between 1 and 9999</h3><a href='/'>Back</a></body></html>");
            return id_err;
        }
    }

    if (has_aquarium_sensor && has_ambient_sensor) {
        esp_err_t role_err = sensor_roles_set_indices(aquarium_sensor_index, ambient_sensor_index);
        if (role_err != ESP_OK) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save sensor role assignment</h3><a href='/'>Back</a></body></html>");
            return role_err;
        }
    }

    if (has_light_source) {
        esp_err_t source_err = light_control_mode_set(next_light_source);
        if (source_err != ESP_OK) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save light control source</h3><a href='/'>Back</a></body></html>");
            return source_err;
        }
    }

    if (has_remote_fan_mode || has_remote_fan_host || has_remote_fan_port) {
        esp_err_t remote_fan_err = remote_fan_config_set(&remote_fan_cfg);
        if (remote_fan_err != ESP_OK) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save remote fan configuration</h3><a href='/'>Back</a></body></html>");
            return remote_fan_err;
        }
    }

    if (has_minimum_fan_intensity) {
        esp_err_t minimum_fan_err = io_set_minimum_fan_intensity(minimum_fan_intensity);
        if (minimum_fan_err != ESP_OK) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save minimum fan intensity</h3><a href='/'>Back</a></body></html>");
            return minimum_fan_err;
        }
    }

    if (has_light_on && has_light_off) {
        esp_task_scheduler_t light_on_task;
        esp_task_scheduler_t light_off_task;
        set_default_light_task(&light_on_task, light_on_hour, light_on_minute);
        set_default_light_task(&light_off_task, light_off_hour, light_off_minute);

        esp_err_t light_on_err = esp_task_scheduler_save("light_on", &light_on_task);
        esp_err_t light_off_err = esp_task_scheduler_save("light_off", &light_off_task);

        if (light_on_err != ESP_OK || light_off_err != ESP_OK) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save light schedule</h3><a href='/'>Back</a></body></html>");
            return ESP_FAIL;
        }
    }

    if (has_co2_on && has_co2_off) {
        esp_task_scheduler_t co2_on_task;
        esp_task_scheduler_t co2_off_task;
        set_default_light_task(&co2_on_task, co2_on_hour, co2_on_minute);
        set_default_light_task(&co2_off_task, co2_off_hour, co2_off_minute);

        esp_err_t co2_on_err = esp_task_scheduler_save("co2_on", &co2_on_task);
        esp_err_t co2_off_err = esp_task_scheduler_save("co2_off", &co2_off_task);

        if (co2_on_err != ESP_OK || co2_off_err != ESP_OK) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/html");
            httpd_resp_sendstr(req,
                               "<html><body><h3>Failed to save CO2 schedule</h3><a href='/'>Back</a></body></html>");
            return ESP_FAIL;
        }
    }

    ESP_LOGI(TAG,
             "Updated via web: min=%.1fC max=%.1fC light_on=%02u:%02u light_off=%02u:%02u co2_on=%02u:%02u co2_off=%02u:%02u aquarium_sensor=%d ambient_sensor=%d log_interval=%lu aquarium_id=%lu fan_min=%u",
             esp_temperature_control_get_min_temperature(),
             esp_temperature_control_get_max_temperature(),
             (unsigned int)light_on_hour,
             (unsigned int)light_on_minute,
             (unsigned int)light_off_hour,
             (unsigned int)light_off_minute,
             (unsigned int)co2_on_hour,
             (unsigned int)co2_on_minute,
             (unsigned int)co2_off_hour,
             (unsigned int)co2_off_minute,
             sensor_roles_get_aquarium_sensor_index(),
             sensor_roles_get_ambient_sensor_index(),
             (unsigned long)aquarium_log_get_interval_seconds(),
             (unsigned long)aquarium_log_get_aquarium_id(),
             (unsigned int)io_get_minimum_fan_intensity());

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, "<html><body><h3>Saved!</h3><a href='/'>Back</a></body></html>");
    return ESP_OK;
}

static esp_err_t light_toggle_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);

    if (blackout_protocol_is_active()) {
        ESP_LOGW(TAG, "Ignoring light toggle from web while blackout protocol is active");
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    if (light_control_mode_is_socket()) {
        ESP_LOGW(TAG, "Ignoring light toggle from web while socket source mode is enabled");
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    light_control(!is_light_on());

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t heat_toggle_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);
    heat_control(!is_heater_on());

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t filter_toggle_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);
    filter_control(!is_filter_on());

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t co2_toggle_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);

    if (blackout_protocol_is_active()) {
        ESP_LOGW(TAG, "Ignoring CO2 toggle from web while blackout protocol is active");
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    bool previous = is_co2_on();
    bool next = !previous;
    ESP_LOGI(TAG, "CO2 toggle requested via web: %s -> %s", previous ? "ON" : "OFF", next ? "ON" : "OFF");
    co2_control(next);

    ESP_LOGI(TAG, "CO2 state after toggle request: %s", is_co2_on() ? "ON" : "OFF");

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t blackout_abort_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);

    esp_err_t abort_err = blackout_protocol_abort();
    if (abort_err != ESP_OK) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Blackout abort failed</h3><a href='/'>Back</a></body></html>");
        return abort_err;
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t blackout_activate_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);

    esp_err_t activate_err = blackout_protocol_activate();
    if (activate_err != ESP_OK) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_sendstr(req,
                           "<html><body><h3>Blackout activation requires valid synchronized time</h3><a href='/'>Back</a></body></html>");
        return activate_err;
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t auto_top_off_stop_toggle_post_handler(httpd_req_t *req)
{
    (void)drain_request_body(req);

    const bool next_enabled = !io_is_auto_top_off_stop_enabled();
    io_set_auto_top_off_stop_enabled(next_enabled);

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 16;
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = root_get_handler,
            .user_ctx = NULL
        };

        httpd_uri_t save = {
            .uri = "/save",
            .method = HTTP_POST,
            .handler = save_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t light_toggle = {
            .uri = "/light-toggle",
            .method = HTTP_POST,
            .handler = light_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t heat_toggle = {
            .uri = "/heat-toggle",
            .method = HTTP_POST,
            .handler = heat_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t co2_toggle = {
            .uri = "/co2-toggle",
            .method = HTTP_POST,
            .handler = co2_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t co2_toggle_get = {
            .uri = "/co2-toggle",
            .method = HTTP_GET,
            .handler = co2_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t filter_toggle = {
            .uri = "/filter-toggle",
            .method = HTTP_POST,
            .handler = filter_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t blackout_activate = {
            .uri = "/blackout-activate",
            .method = HTTP_POST,
            .handler = blackout_activate_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t blackout_abort = {
            .uri = "/blackout-abort",
            .method = HTTP_POST,
            .handler = blackout_abort_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t auto_top_off_stop_toggle = {
            .uri = "/auto-top-off-stop-toggle",
            .method = HTTP_POST,
            .handler = auto_top_off_stop_toggle_post_handler,
            .user_ctx = NULL
        };

        httpd_uri_t temperature = {
            .uri = "/temperature",
            .method = HTTP_GET,
            .handler = temperature_get_handler,
            .user_ctx = NULL
        };

        httpd_uri_t style = {
            .uri = "/style.css",
            .method = HTTP_GET,
            .handler = style_get_handler,
            .user_ctx = NULL
        };

        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &save));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &light_toggle));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &heat_toggle));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &co2_toggle));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &co2_toggle_get));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &filter_toggle));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &blackout_activate));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &blackout_abort));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &auto_top_off_stop_toggle));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &temperature));
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &style));
    }

    return server;
}
