#pragma once

#include <cstdint>
#include <cstring>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "event_bus.hpp"

// Configuração fixa de tempo de pulso (ms)
constexpr uint32_t FIXED_PULSE_TIME_MS = 100;

enum class DeviceType : uint8_t {ON_OFF = 0, PULSE = 1, TIMER = 2};

enum class ButtonType : uint8_t {SWITCH_BUTTON = 0, PULSE_BUTTON = 1, NO_BUTTON = 2};

// Estruturas de dados em RAM
struct DispConfig {
    char device_id[13]       = "";
    char device_mac[18]      = "";
    char device_name[32]     = "";
    char wifi_ssid[32]       = "";
    char wifi_pass[64]       = "";
    char internal_pass[64]   = "";
    bool use_internal_pass   = false;
    DeviceType dev_type      = DeviceType::ON_OFF;
    ButtonType btn_type      = ButtonType::PULSE_BUTTON;
    uint32_t timer_time_sec  = 60;
};

struct DispState {
    bool relay_state = false;
};

namespace StorageManager {
    // Variáveis globais para leitura rápida na RAM
    extern DispConfig config;
    extern DispState state;
    esp_err_t init();
}