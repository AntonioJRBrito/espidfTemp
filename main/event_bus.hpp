#pragma once
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>
#include "unordered_map"

enum class EventDomain : uint8_t {NETWORK,READY,DEVICE,SOCKET,WEB,HUE,MQTT,OTA,STORAGE};
enum class EventId : int32_t {
    NONE=0,READY_ALL,
    NET_READY,NET_IFOK,
    DEV_READY,
    SOC_READY,
    WEB_READY,WEB_STARTED,
    HUE_READY,
    MQT_READY,
    STO_READY,STO_RELAYCHANGE,STO_RELAYSAVED,STO_CREDENTIALCHANGE,STO_CREDENTIALSAVED,STO_FACTORYRESET,STO_RESETCOMPLETE,STO_COMPLETE,
    OTA_READY
};
struct EventPayload {void* data; size_t size;};
namespace EventBus {
    esp_err_t init();
    esp_err_t post(EventDomain domain, EventId id, void* data = nullptr, size_t size = 0, TickType_t timeout = 0);
    esp_err_t regHandler(EventDomain domain, esp_event_handler_t handler, void* arg = nullptr);
    esp_err_t unregHandler(EventDomain domain, esp_event_handler_t handler);
}