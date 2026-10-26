#pragma once

// --- ESP-IDF Headers ---
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

// --- LwIP / Socket Headers ---
#include "lwip/sockets.h"
#include "lwip/netdb.h"

// --- C++ Standard Headers ---
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>

// --- Project Headers ---
#include "storage_manager.hpp"
#include "net_manager.hpp"
#include "event_bus.hpp"

namespace SocketManager {
    esp_err_t init();
    esp_err_t sendToClient(int fd, const char* message);
    void broadcastToAllClients(const char* message);
    esp_err_t stop();
}