#pragma once
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "event_bus.hpp"
#include "storage_manager.hpp"
#include <vector>
#include <mutex>
#include <cstring>
#include <string>
#include <set>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include "esp_timer.h"
#include <algorithm>

namespace SocketManager {
    esp_err_t init();
    esp_err_t start(httpd_handle_t server);
    esp_err_t stop();
    esp_err_t sendToClient(int fd, const char* message);
    void broadcastToAllClients(const char* message);
    struct WebSocketClient {
        int fd;
        WebSocketClient(int file_descriptor) : fd(file_descriptor) {}
        bool operator==(int other_fd) const { return fd == other_fd; }
    };
}