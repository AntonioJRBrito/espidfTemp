#pragma once
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "event_bus.hpp"
#include "esp_netif.h"
#include "storage_manager.hpp"
#include "net_manager.hpp"
#include <string>
#include <cstring>
#include <cstdio>

namespace WebManager {
    esp_err_t init();
    httpd_handle_t get_server_handle();
}