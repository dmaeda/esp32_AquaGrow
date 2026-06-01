// ...existing code...
#pragma once

#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include "esp_http_server.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <ctype.h>

#ifdef __cplusplus
extern "C" {
#endif

httpd_handle_t start_webserver(void);

#endif // WEB_SERVER_H
#ifdef __cplusplus
}
#endif
// ...existing code...