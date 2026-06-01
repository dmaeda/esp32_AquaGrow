idf_component_register(SRCS "blackout_protocol.c" "light_control_mode.c" "socket_server.c" "web_style.c" "web_server.c" "main.c" "io_manager.c" "aquarium_log.c" "sensor_roles.c" "remote_fan_config.c"
                    INCLUDE_DIRS "./include"
                    REQUIRES aquarium_board ssd1306 esp32_wifi_manager esp_timesync_scheduler esp_event esp_netif esp_ds18b20 esp_temperature_control esp_driver_ledc esp_http_server esp_http_client esp_app_format lwip)
