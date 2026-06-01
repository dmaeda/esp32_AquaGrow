#pragma once

#ifndef SOCKET_SERVER_H
#define SOCKET_SERVER_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t socket_server_start(void);
esp_err_t socket_server_stop(void);

#ifdef __cplusplus
}
#endif

#endif
