#include "socket_server.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "io_manager.h"
#include "blackout_protocol.h"
#include "light_control_mode.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "esp_log.h"

#define SOCKET_SERVER_PORT 9090
#define SOCKET_SERVER_TASK_STACK 6144
#define SOCKET_SERVER_TASK_PRIORITY 5
#define SOCKET_SERVER_RECV_TIMEOUT_MS 10000
#define SOCKET_SERVER_RETRY_DELAY_MS 1000
#define SOCKET_SERVER_BUFFER_SIZE 256

static const char *TAG = "socket_server";

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_server_task_handle = NULL;
static int s_listen_fd = -1;
static bool s_stop_requested = false;

static void socket_server_task(void *arg);
static bool extract_json_string(const char *json, const char *key, char *out, size_t out_size);
static bool extract_json_int(const char *json, const char *key, int *out_value);
static void trim_crlf(char *text);
static esp_err_t process_status_message(const char *payload, char *response, size_t response_size);

static void ensure_lock(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static void close_listen_socket_locked(void)
{
    if (s_listen_fd >= 0) {
        shutdown(s_listen_fd, SHUT_RDWR);
        close(s_listen_fd);
        s_listen_fd = -1;
    }
}

esp_err_t socket_server_start(void)
{
    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (s_server_task_handle != NULL) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    s_stop_requested = false;

    BaseType_t created = xTaskCreate(socket_server_task,
                                     "socket_server",
                                     SOCKET_SERVER_TASK_STACK,
                                     NULL,
                                     SOCKET_SERVER_TASK_PRIORITY,
                                     &s_server_task_handle);
    xSemaphoreGive(s_lock);

    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create socket server task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Socket server task started");
    return ESP_OK;
}

esp_err_t socket_server_stop(void)
{
    ensure_lock();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_stop_requested = true;
    close_listen_socket_locked();

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Socket server stop requested");
    return ESP_OK;
}

static bool is_stop_requested(void)
{
    bool stop = false;

    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        stop = s_stop_requested;
        xSemaphoreGive(s_lock);
    }

    return stop;
}

static void set_listen_socket(int fd)
{
    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_listen_fd = fd;
        xSemaphoreGive(s_lock);
    }
}

static void close_listen_socket_from_task(int listen_fd)
{
    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (s_listen_fd == listen_fd && s_listen_fd >= 0) {
            close(s_listen_fd);
            s_listen_fd = -1;
        }
        xSemaphoreGive(s_lock);
    }
}

static void clear_task_handle(void)
{
    ensure_lock();
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_server_task_handle = NULL;
        s_listen_fd = -1;
        xSemaphoreGive(s_lock);
    }
}

static int create_listen_socket(void)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        return -1;
    }

    int reuse_addr = 1;
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr)) < 0) {
        ESP_LOGW(TAG, "setsockopt(SO_REUSEADDR) failed: errno=%d", errno);
    }

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(SOCKET_SERVER_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(listen_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "bind() failed on port %d: errno=%d", SOCKET_SERVER_PORT, errno);
        close(listen_fd);
        return -1;
    }

    if (listen(listen_fd, 4) < 0) {
        ESP_LOGE(TAG, "listen() failed: errno=%d", errno);
        close(listen_fd);
        return -1;
    }

    ESP_LOGI(TAG, "Listening on TCP port %d", SOCKET_SERVER_PORT);
    return listen_fd;
}

static void handle_client_connection(int client_fd, const struct sockaddr_in *client_addr)
{
    char payload[SOCKET_SERVER_BUFFER_SIZE] = {0};
    char response[96] = {0};
    int total_received = 0;

    if (client_addr != NULL) {
        ESP_LOGI(TAG,
                 "Client connected: %s:%u",
                 inet_ntoa(client_addr->sin_addr),
                 (unsigned int)ntohs(client_addr->sin_port));
    }

    struct timeval recv_timeout = {
        .tv_sec = SOCKET_SERVER_RECV_TIMEOUT_MS / 1000,
        .tv_usec = (SOCKET_SERVER_RECV_TIMEOUT_MS % 1000) * 1000,
    };
    (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));

    while (total_received < (int)sizeof(payload) - 1) {
        int received = recv(client_fd,
                            payload + total_received,
                            (int)sizeof(payload) - 1 - total_received,
                            0);
        if (received < 0) {
            ESP_LOGW(TAG, "recv() failed: errno=%d", errno);
            snprintf(response, sizeof(response), "ERR recv_failed\n");
            break;
        }

        if (received == 0) {
            break;
        }

        total_received += received;
        payload[total_received] = '\0';

        if (strchr(payload, '\n') != NULL) {
            break;
        }
    }

    if (total_received <= 0) {
        if (response[0] == '\0') {
            snprintf(response, sizeof(response), "ERR empty_message\n");
        }
    } else {
        trim_crlf(payload);
        esp_err_t process_err = process_status_message(payload, response, sizeof(response));
        if (process_err != ESP_OK) {
            ESP_LOGW(TAG, "Invalid light status message: %s", payload);
        }
    }

    (void)send(client_fd, response, strlen(response), 0);
    close(client_fd);
}

static void socket_server_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (is_stop_requested()) {
            break;
        }

        int listen_fd = create_listen_socket();
        if (listen_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(SOCKET_SERVER_RETRY_DELAY_MS));
            continue;
        }

        set_listen_socket(listen_fd);

        while (!is_stop_requested()) {
            struct sockaddr_in client_addr = {0};
            socklen_t client_addr_len = sizeof(client_addr);

            int client_fd = accept(listen_fd,
                                   (struct sockaddr *)&client_addr,
                                   &client_addr_len);
            if (client_fd < 0) {
                if (is_stop_requested()) {
                    break;
                }

                ESP_LOGW(TAG, "accept() failed: errno=%d", errno);
                continue;
            }

            handle_client_connection(client_fd, &client_addr);
        }

        close_listen_socket_from_task(listen_fd);

        if (!is_stop_requested()) {
            vTaskDelay(pdMS_TO_TICKS(SOCKET_SERVER_RETRY_DELAY_MS));
        }
    }

    clear_task_handle();
    ESP_LOGI(TAG, "Socket server task stopped");
    vTaskDelete(NULL);
}

static const char *find_json_key(const char *json, const char *key)
{
    if (json == NULL || key == NULL) {
        return NULL;
    }

    char token[32] = {0};
    int written = snprintf(token, sizeof(token), "\"%s\"", key);
    if (written <= 0 || written >= (int)sizeof(token)) {
        return NULL;
    }

    return strstr(json, token);
}

static bool extract_json_string(const char *json, const char *key, char *out, size_t out_size)
{
    if (json == NULL || key == NULL || out == NULL || out_size == 0) {
        return false;
    }

    const char *key_ptr = find_json_key(json, key);
    if (key_ptr == NULL) {
        return false;
    }

    const char *colon = strchr(key_ptr, ':');
    if (colon == NULL) {
        return false;
    }

    const char *value_start = colon + 1;
    while (*value_start != '\0' && isspace((unsigned char)*value_start)) {
        value_start++;
    }

    if (*value_start != '"') {
        return false;
    }
    value_start++;

    const char *value_end = strchr(value_start, '"');
    if (value_end == NULL) {
        return false;
    }

    size_t value_len = (size_t)(value_end - value_start);
    if (value_len == 0 || value_len >= out_size) {
        return false;
    }

    memcpy(out, value_start, value_len);
    out[value_len] = '\0';
    return true;
}

static bool extract_json_int(const char *json, const char *key, int *out_value)
{
    if (json == NULL || key == NULL || out_value == NULL) {
        return false;
    }

    const char *key_ptr = find_json_key(json, key);
    if (key_ptr == NULL) {
        return false;
    }

    const char *colon = strchr(key_ptr, ':');
    if (colon == NULL) {
        return false;
    }

    const char *value_start = colon + 1;
    while (*value_start != '\0' && isspace((unsigned char)*value_start)) {
        value_start++;
    }

    char *end_ptr = NULL;
    long parsed = strtol(value_start, &end_ptr, 10);
    if (end_ptr == value_start) {
        return false;
    }

    *out_value = (int)parsed;
    return true;
}

static void trim_crlf(char *text)
{
    if (text == NULL) {
        return;
    }

    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\r' || text[len - 1] == '\n')) {
        text[len - 1] = '\0';
        len--;
    }
}

static esp_err_t process_status_message(const char *payload, char *response, size_t response_size)
{
    if (!light_control_mode_is_socket()) {
        snprintf(response, response_size, "ERR light_control_source_is_not_socket\n");
        return ESP_ERR_INVALID_STATE;
    }

    char state[8] = {0};
    int brightness = -1;
    bool brightness_present = extract_json_int(payload, "brightness", &brightness);

    if (!extract_json_string(payload, "state", state, sizeof(state))) {
        snprintf(response, response_size, "ERR missing_or_invalid_state\n");
        return ESP_ERR_INVALID_ARG;
    }

    bool turn_on = false;
    if (strcasecmp(state, "ON") == 0) {
        turn_on = true;
    } else if (strcasecmp(state, "OFF") == 0) {
        turn_on = false;
    } else {
        snprintf(response, response_size, "ERR state_must_be_ON_or_OFF\n");
        return ESP_ERR_INVALID_ARG;
    }

    if (brightness_present && (brightness < 0 || brightness > 100)) {
        snprintf(response, response_size, "ERR brightness_out_of_range\n");
        return ESP_ERR_INVALID_ARG;
    }

    if (turn_on && blackout_protocol_is_active()) {
        snprintf(response, response_size, "ERR blackout_active\n");
        return ESP_ERR_INVALID_STATE;
    }

    light_control(turn_on);

    if (brightness_present) {
        snprintf(response,
                 response_size,
                 "ACK state=%s brightness=%d_ignored\n",
                 turn_on ? "ON" : "OFF",
                 brightness);
    } else {
        snprintf(response, response_size, "ACK state=%s\n", turn_on ? "ON" : "OFF");
    }

    ESP_LOGI(TAG,
             "Applied light state from socket message: state=%s%s",
             turn_on ? "ON" : "OFF",
             brightness_present ? " brightness=ignored" : "");

    return ESP_OK;
}
