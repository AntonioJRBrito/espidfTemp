#pragma once
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>
#include "unordered_map"

enum class EventDomain : uint8_t {NETWORK,READY,DEVICE,SOCKET,WEB,HUE,MQTT,OTA,STORAGE};

enum class EventId : int32_t {
    NONE=0,SYS_READYALL,
    NET_READY,NET_IFOK,NET_SSIDNEEDCHANGE,NET_CONNECTFAIL,NET_SCANCOMPLETE,NET_STAGOTIP,NET_STADISCONNECTED,
    DEV_READY,DEV_TEMPCHANGE,DEV_HUMCHANGE,DEV_ALARMCHANGE,
    SOC_READY,SOC_DEVNEEDCHANGE,SOC_TRYCONNECT,SOC_DEVSAVED,SOC_TRYSCAN,
    WEB_READY,WEB_STARTED,
    HUE_READY,HUE_CENTRALIP,
    MQT_READY,MQT_CONNECTED,MQT_DISCONNECTED,MQT_SUBSCRIBED,MQT_DATARECEIVED,MQT_SEND,MQT_READYTOPUBLISH,
    STO_READY,STO_WIFISAVED,STO_DEVSAVED,STO_RESETCOMPLETE,STO_COMPLETE,
    OTA_READY,OTA_FACTORYRESET
};

struct EventPayload {void* data; size_t size;};

struct SensorTelemetry {
    int8_t temperature;
    int8_t humidity;
    uint8_t alarm; // 0 ou 1 (SNA)
};

namespace EventBus {
    esp_err_t init();
    esp_err_t post(EventDomain domain, EventId id, void* data = nullptr, size_t size = 0, TickType_t timeout = 0);
    esp_err_t regHandler(EventDomain domain, esp_event_handler_t handler, void* arg = nullptr);
    esp_err_t unregHandler(EventDomain domain, esp_event_handler_t handler);
}