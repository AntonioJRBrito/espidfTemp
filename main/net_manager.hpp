#pragma once

#include "freertos/FreeRTOS.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "dns_server.h" 
#include "mdns.h"
#include "storage_manager.hpp"
#include "event_bus.hpp"
#include <string>

namespace NetManager
{
    esp_err_t init();
    static esp_err_t startAP();
    static esp_err_t initMDNS();
    static void onEventReadyBus(void*, esp_event_base_t base, int32_t id, void*);
    static void onWifiEvent(void*, esp_event_base_t base, int32_t id, void* data);
    static void onIPEvent(void*, esp_event_base_t base, int32_t id, void* data);
}