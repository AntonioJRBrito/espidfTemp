#pragma once
#include "esp_err.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <mutex>
#include "dns_server.h"
#include "storage_manager.hpp"
#include "event_bus.hpp"

namespace NetManager {
    esp_err_t init();
    void get_scan_results(char* dest, size_t max_len);
    // true se addr (ordem de rede) é o IP do próprio SoftAP: conexão chegou pelo AP.
    bool isApLocalAddress(uint32_t addr);
    bool isApSocket(int fd);
    void get_ap_ip(char* dest, size_t max_len);
}