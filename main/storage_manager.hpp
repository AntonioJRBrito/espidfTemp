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
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include "event_bus.hpp"

enum class AlarmMode : uint8_t { NO_ALARM = 0, ABOVE = 1, BELOW = 2 };

// Faixa aceita para o setpoint do alarme (faixa útil do AHT10).
constexpr int8_t ALARM_TEMP_MIN = -40;
constexpr int8_t ALARM_TEMP_MAX = 85;

struct DispConfig {
    char device_id[13]       = "";
    char device_mac[18]      = "";
    char device_name[32]     = "";
    char wifi_ssid[33]       = "";
    char wifi_pass[65]       = "";
    char internal_pass[65]   = "";
    char central_id[13]      = "";   // CentralHome pareada (ID = MAC STA em hex)
    bool use_internal_pass   = false;
    AlarmMode alarm_mode     = AlarmMode::NO_ALARM;
    int8_t alarm_temp        = 30;
};
struct DispState {
    std::atomic<int8_t> temperature{0};
    std::atomic<int8_t> humidity{0};
    std::atomic<uint8_t> alarm_state{0};
    std::atomic<bool> sensor_fault{false};
};
namespace StorageManager {
    extern DispConfig config;
    extern DispState state;
    extern std::atomic<bool> disp_connected;
    extern char current_ip[16];
    extern char central_ip[16];
    esp_err_t init();
    // Nome do sensor: 1..31 bytes UTF-8 válidos, sem caracteres de controle nem " \ : | < > & '
    bool isValidDeviceName(const char* name);
    // Hostname mDNS derivado do nome (minúsculas, a-z 0-9 e '-', acentos removidos).
    std::string hostnameFromName(const char* name);
    // Grava (ou apaga, com "") a CentralHome pareada.
    void setPairedCentral(const char* central_id);
}
