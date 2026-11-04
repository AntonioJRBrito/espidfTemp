#include "hue_manager.hpp"

static const char* TAG = "HueManager";
namespace HueManager {
    static TaskHandle_t announcer_task_handle = nullptr;
    static TaskHandle_t listener_task_handle  = nullptr;
    static std::atomic<bool> announcer_running(false);
    static std::atomic<bool> listener_running(false);
    static int announcer_sock = -1;
    static int listener_sock  = -1;
    static const char* SSDP_NOTIFY_TEMPLATE = 
        "NOTIFY * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "LOCATION: http://%s:80/description.xml\r\n"        // IP
        "NT: upnp:rootdevice\r\n"
        "NTS: ssdp:alive\r\n"
        "SERVER: Linux/3.14 UPnP/1.0 IpBridge/1.24\r\n"
        "USN:%s::upnp:rootdevice\r\n"                       // ID
        "MAN: TRUEIADSP\r\n"
        "\r\n";
    static const char* SSDP_MSEARCH_TEMPLATE = 
        "HTTP/1.1 200 OK\r\n"
        "EXT:\r\n"
        "CACHE-CONTROL: max-age=100\r\n"
        "LOCATION: http://%s:80/description.xml\r\n"                    // IP
        "SERVER: FreeRTOS/6.0.5, UPnP/1.0, IpBridge/1.17.0\r\n"
        "hue-bridgeid: %s\r\n"                                          // ID
        "ST: urn:schemas-upnp-org:device:basic:1\r\n"
        "USN: uuid:2f402f80-da50-11e1-9b23-%s::upnp:rootdevice\r\n"     // ID
        "\r\n";
    static void ssdp_announce_task(void* pvParameters) {
        announcer_running = true;
        announcer_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (announcer_sock < 0) { 
            ESP_LOGE(TAG, "Falha ao criar announcer socket"); 
            announcer_running = false; 
            vTaskDelete(nullptr); 
            return; 
        }
        int reuse = 1;
        setsockopt(announcer_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        uint8_t ttl = 2;
        setsockopt(announcer_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = inet_addr(SSDP_ADDR);
        addr.sin_port = htons(SSDP_PORT);
        ESP_LOGI(TAG, "SSDP announcer iniciado");
        char buffer[512];
        while (announcer_running) {
            const char* ip = StorageManager::current_ip;
            const char* id = StorageManager::config.device_id;
            int len = snprintf(buffer, sizeof(buffer), SSDP_NOTIFY_TEMPLATE, ip, id);
            if (len > 0) {
                sendto(announcer_sock, buffer, len, 0, (struct sockaddr*)&addr, sizeof(addr));
            }
            for (int i = 0; i < 30 && announcer_running; ++i) { 
                vTaskDelay(pdMS_TO_TICKS(1000)); 
            }
        }
        if (announcer_sock >= 0) { 
            shutdown(announcer_sock, SHUT_RDWR);
            close(announcer_sock); 
            announcer_sock = -1; 
        }
        ESP_LOGI(TAG, "Announcer finalizado");
        announcer_task_handle = nullptr;
        vTaskDelete(nullptr);
    }
    static void ssdp_listener_task(void* pvParameters) {
        listener_running = true;
        listener_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (listener_sock < 0) { 
            ESP_LOGE(TAG, "Falha ao criar listener socket"); 
            listener_running = false; 
            vTaskDelete(nullptr); 
            return; 
        }
        int reuse = 1;
        setsockopt(listener_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(SSDP_PORT);
        if (bind(listener_sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(listener_sock);
            listener_sock = -1;
            listener_running = false;
            vTaskDelete(nullptr);
            return;
        }
        struct ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(SSDP_ADDR);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(listener_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
            close(listener_sock);
            listener_sock = -1;
            listener_running = false;
            vTaskDelete(nullptr);
            return;
        }
        ESP_LOGI(TAG, "SSDP listener iniciado na porta 1900");
        char rx_buffer[1024];
        char tx_buffer[512];
        while (listener_running) {
            fd_set readfds;
            FD_ZERO(&readfds);
            FD_SET(listener_sock, &readfds);
            struct timeval timeout{};
            timeout.tv_sec = 1;
            timeout.tv_usec = 0;
            int activity = select(listener_sock + 1, &readfds, nullptr, nullptr, &timeout);
            if (activity > 0 && FD_ISSET(listener_sock, &readfds)) {
                struct sockaddr_in src_addr{};
                socklen_t src_addr_len = sizeof(src_addr);
                int len = recvfrom(listener_sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr*)&src_addr, &src_addr_len);
                if (len > 0) {
                    rx_buffer[len] = '\0';
                    if (strstr(rx_buffer, "TRUEIACTR")) {
                        char ip_detectado[16];
                        snprintf(ip_detectado, sizeof(ip_detectado), "%s", inet_ntoa(src_addr.sin_addr));
                        if (strcmp(StorageManager::central_ip, ip_detectado) != 0) {
                            strncpy(StorageManager::central_ip, ip_detectado, sizeof(StorageManager::central_ip) - 1);
                            StorageManager::central_ip[sizeof(StorageManager::central_ip) - 1] = '\0';
                            ESP_LOGI(TAG, "CentralHome identificada! IP: %s", StorageManager::central_ip);
                            EventBus::post(EventDomain::HUE, EventId::HUE_CENTRALIP, nullptr, 0, portMAX_DELAY);
                        }
                    }
                    if (strstr(rx_buffer, "M-SEARCH") && strstr(rx_buffer, "ssdp:discover") && 
                       (strstr(rx_buffer, "ssdp:all") || strstr(rx_buffer, "upnp:rootdevice") || strstr(rx_buffer, "urn:schemas-upnp-org:device:basic:1"))) {
                        vTaskDelay(pdMS_TO_TICKS(esp_random() % 100));
                        const char* ip = StorageManager::current_ip;
                        const char* id = StorageManager::config.device_id;
                        int tx_len = snprintf(tx_buffer, sizeof(tx_buffer), SSDP_MSEARCH_TEMPLATE, ip, id, id);
                        ESP_LOGW(TAG, "M-SEARCH de %s:%d -> Respondendo...", inet_ntoa(src_addr.sin_addr), ntohs(src_addr.sin_port));
                        if (tx_len > 0) {
                            sendto(listener_sock, tx_buffer, tx_len, 0, (struct sockaddr*)&src_addr, src_addr_len);
                        }
                    }
                }
            }
        }
        if (listener_sock >= 0) {
            shutdown(listener_sock, SHUT_RDWR);
            close(listener_sock);
            listener_sock = -1;
        }
        ESP_LOGI(TAG, "Listener finalizado");
        listener_task_handle = nullptr;
        vTaskDelete(nullptr);
    }
    void start_ssdp_announcer() {
        if (announcer_task_handle != nullptr) { return; }
        xTaskCreatePinnedToCore(ssdp_announce_task, "ssdp_announce", 4096, nullptr, 5, &announcer_task_handle, 0);
    }
    void start_ssdp_listener() {
        if (listener_task_handle != nullptr) { return; }
        xTaskCreatePinnedToCore(ssdp_listener_task, "ssdp_listener", 4096, nullptr, 5, &listener_task_handle, 0);
    }
    void stop_ssdp_announcer() {
        if (announcer_task_handle == nullptr) { return; }
        announcer_running = false;
        if (announcer_sock >= 0) { 
            shutdown(announcer_sock, SHUT_RDWR);
            close(announcer_sock);
            announcer_sock = -1; 
        }
    }
    void stop_ssdp_listener() {
        if (listener_task_handle == nullptr) { return; }
        listener_running = false;
        if (listener_sock >= 0) { 
            shutdown(listener_sock, SHUT_RDWR);
            close(listener_sock);
            listener_sock = -1; 
        }
    }
    static void onEventNetworkBus(void* handler_args, esp_event_base_t base, int32_t id, void* data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::NET_STAGOTIP) {
            ESP_LOGI(TAG, "IP pronto! Iniciando SSDP...");
            start_ssdp_announcer();
            start_ssdp_listener();
        }
        else if (evt == EventId::NET_STADISCONNECTED || evt == EventId::NET_CONNECTFAIL) {
            ESP_LOGI(TAG, "Rede caiu! Parando SSDP...");
            stop_ssdp_announcer();
            stop_ssdp_listener();
        }
    }
    void init() {
        ESP_LOGI(TAG, "Inicializando HueManager...");
        EventBus::regHandler(EventDomain::NETWORK, &onEventNetworkBus, nullptr);
        EventBus::post(EventDomain::READY, EventId::HUE_READY);
    }
}