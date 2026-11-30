#pragma once
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <cstdint>
#include <cstring>
#include <cstdio>
#include "event_bus.hpp"

enum class AlarmMode : uint8_t { NO_ALARM = 0, ABOVE = 1, BELOW = 2 };

struct DispConfig {
    char device_id[13]       = "";
    char device_mac[18]      = "";
    char device_name[32]     = "";
    char wifi_ssid[32]       = "";
    char wifi_pass[64]       = "";
    char internal_pass[64]   = "";
    bool use_internal_pass   = false;
    AlarmMode alarm_mode     = AlarmMode::NO_ALARM;
    int8_t alarm_temp        = 30;
};

struct DispState {
    int8_t temperature   = 0;
    int8_t humidity      = 0;
    uint8_t alarm_state  = 0;
};

namespace StorageManager {
    extern DispConfig config;
    extern DispState state;
    extern bool disp_connected;
    extern char current_ip[16];
    extern char central_ip[16];
    esp_err_t init();
}