#pragma once

#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "event_bus.hpp"
#include "storage_manager.hpp"

namespace WebManager {
    esp_err_t init();
}