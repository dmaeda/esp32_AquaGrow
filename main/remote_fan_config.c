#include "remote_fan_config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#define REMOTE_FAN_NVS_NAMESPACE "remote_fan"
#define REMOTE_FAN_KEY_ENABLED "enabled"
#define REMOTE_FAN_KEY_HOST "host"
#define REMOTE_FAN_KEY_PORT "port"

static const char *TAG = "remote_fan_cfg";

static remote_fan_config_t s_cfg = {
    .enabled = false,
    .host = "",
    .port = REMOTE_FAN_DEFAULT_PORT,
};
static bool s_loaded = false;

static void remote_fan_set_defaults(remote_fan_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }

    cfg->enabled = false;
    cfg->host[0] = '\0';
    cfg->port = REMOTE_FAN_DEFAULT_PORT;
}

static esp_err_t remote_fan_load_from_nvs(remote_fan_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    remote_fan_set_defaults(cfg);

    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(REMOTE_FAN_NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    uint8_t enabled = 0;
    err = nvs_get_u8(nvs_handle, REMOTE_FAN_KEY_ENABLED, &enabled);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(nvs_handle);
        return err;
    }
    cfg->enabled = (enabled != 0);

    size_t host_len = sizeof(cfg->host);
    err = nvs_get_str(nvs_handle, REMOTE_FAN_KEY_HOST, cfg->host, &host_len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        cfg->host[0] = '\0';
    } else if (err != ESP_OK) {
        nvs_close(nvs_handle);
        return err;
    }

    uint16_t port = REMOTE_FAN_DEFAULT_PORT;
    err = nvs_get_u16(nvs_handle, REMOTE_FAN_KEY_PORT, &port);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        port = REMOTE_FAN_DEFAULT_PORT;
    } else if (err != ESP_OK) {
        nvs_close(nvs_handle);
        return err;
    }
    cfg->port = port;

    nvs_close(nvs_handle);
    return ESP_OK;
}

static esp_err_t remote_fan_save_to_nvs(const remote_fan_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(REMOTE_FAN_NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(nvs_handle, REMOTE_FAN_KEY_ENABLED, cfg->enabled ? 1U : 0U);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs_handle, REMOTE_FAN_KEY_HOST, cfg->host);
    }
    if (err == ESP_OK) {
        err = nvs_set_u16(nvs_handle, REMOTE_FAN_KEY_PORT, cfg->port);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);
    return err;
}

esp_err_t remote_fan_config_get(remote_fan_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_loaded) {
        esp_err_t err = remote_fan_load_from_nvs(&s_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to load remote fan config from NVS: %s", esp_err_to_name(err));
        }
        s_loaded = true;
    }

    *cfg = s_cfg;
    return ESP_OK;
}

esp_err_t remote_fan_config_set(const remote_fan_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (cfg->port == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (cfg->enabled && cfg->host[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    remote_fan_config_t next = *cfg;
    next.host[sizeof(next.host) - 1] = '\0';

    esp_err_t err = remote_fan_save_to_nvs(&next);
    if (err != ESP_OK) {
        return err;
    }

    s_cfg = next;
    s_loaded = true;
    return ESP_OK;
}
