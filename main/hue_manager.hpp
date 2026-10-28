#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "event_bus.hpp"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "storage_manager.hpp"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "lwip/igmp.h"
#include <atomic>
#include <cstdio>
#include <string>
#include <cstring>
#include <ctype.h>
#include <stdbool.h>

namespace HueManager
{
    constexpr uint16_t SSDP_PORT = 1900;
    constexpr const char* SSDP_ADDR = "239.255.255.250";

    void init();
    void start_ssdp_announcer();
    void stop_ssdp_announcer();
    void start_ssdp_listener();
    void stop_ssdp_listener();
}