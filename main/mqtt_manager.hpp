#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "event_bus.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include "esp_timer.h"
#include "storage_manager.hpp"
#include <string>

namespace MqttManager {
    esp_err_t init();
}