#include "socket_manager.hpp"

static const char* TAG = "SocketManager";

namespace SocketManager {
    static std::vector<WebSocketClient> ws_clients;
    static std::mutex clients_mutex;
    static httpd_handle_t ws_server = nullptr;
    static bool ws_registered = false;
    static httpd_uri_t ws_uri;

    // Keep-Alive
    static const int64_t KEEP_INTERVAL_MS = 15 * 1000;
    static esp_timer_handle_t keep_timer = nullptr;
    static std::set<int> pending_keep_fds;
    static std::mutex pending_mutex;

    // --- Helpers de String Delimitada ---
    static std::string extractValue(const std::string& message, const std::string& key) {
        size_t key_pos = message.find(key + ":");
        if (key_pos == std::string::npos) return "";
        size_t val_start = key_pos + key.length() + 1;
        size_t val_end = message.find("|", val_start);
        if (val_end == std::string::npos) val_end = message.length();
        return message.substr(val_start, val_end - val_start);
    }

    // Adaptado para a nova struct DispConfig
    static bool hasPasswordConfigured() {
        if (StorageManager::config.use_internal_pass) {
            return (strlen(StorageManager::config.internal_pass) > 0);
        } else {
            return (strlen(StorageManager::config.wifi_pass) > 0);
        }
    }

    static bool checkPassword(const std::string& pwd) {
        if (!hasPasswordConfigured()) return true;
        if (StorageManager::config.use_internal_pass) {
            return (pwd == StorageManager::config.internal_pass);
        } else {
            return (pwd == StorageManager::config.wifi_pass);
        }
    }

    static std::string getSocketContext(int fd) {
        struct sockaddr_in addr;
        socklen_t addr_len = sizeof(addr);
        if (getsockname(fd, (struct sockaddr*)&addr, &addr_len) == 0) {
            char ipstr[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &addr.sin_addr, ipstr, sizeof(ipstr));
            if (strcmp(ipstr, "192.168.4.1") == 0) return "AP";
        }
        return "STA"; 
    }

    // --- Gerenciamento de Clientes e Keep-Alive ---
    static void addClientIfNeeded(int fd) {
        std::lock_guard<std::mutex> lk(clients_mutex);
        auto it = std::find_if(ws_clients.begin(), ws_clients.end(), [fd](const WebSocketClient &c){ return c.fd == fd; });
        if(it == ws_clients.end()) ws_clients.emplace_back(fd);
    }

    static void removeClientByFd(int fd) {
        std::lock_guard<std::mutex> lk(clients_mutex);
        auto it = std::find_if(ws_clients.begin(), ws_clients.end(), [fd](const WebSocketClient &c){ return c.fd == fd; });
        if (it != ws_clients.end()) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
            ws_clients.erase(it);
        }
    }

    static void keep_timer_cb(void* arg) {
        std::vector<int> to_kill;
        {
            std::lock_guard<std::mutex> lk(pending_mutex);
            for (int fd : pending_keep_fds) to_kill.push_back(fd);
            pending_keep_fds.clear();
        }
        for (int fd : to_kill) removeClientByFd(fd);

        std::vector<int> current_fds;
        {
            std::lock_guard<std::mutex> lk(clients_mutex);
            for (const auto &c : ws_clients) current_fds.push_back(c.fd);
        }
        for (int fd : current_fds) {
            if (sendToClient(fd, "keep") == ESP_OK) {
                std::lock_guard<std::mutex> lk(pending_mutex);
                pending_keep_fds.insert(fd);
            } else {
                removeClientByFd(fd);
            }
        }
    }

    // --- Tratador Principal de Requisições do WebSocket ---
    static esp_err_t ws_handler(httpd_req_t* req) {
        if (req->method == HTTP_GET) {
            int fd = httpd_req_to_sockfd(req);
            addClientIfNeeded(fd);
            return ESP_OK;
        }

        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT; 
        
        esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
        if (ret != ESP_OK || ws_pkt.len == 0) return ret;

        uint8_t* buf = (uint8_t*)calloc(1, ws_pkt.len + 1);
        if (!buf) return ESP_ERR_NO_MEM;
        
        ws_pkt.payload = buf;
        ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
        
        if (ret == ESP_OK) {
            buf[ws_pkt.len] = '\0';
            std::string message((char*)buf);
            int fd = httpd_req_to_sockfd(req);

            if (message.find("CMD:HOST") == 0) {
                std::string netContext = getSocketContext(fd);
                bool passConfigured = false;

                // Verificação estrita baseada nas suas variáveis reais da RAM
                if (StorageManager::config.use_internal_pass) {
                    passConfigured = (strlen(StorageManager::config.internal_pass) > 0);
                } else {
                    passConfigured = (strlen(StorageManager::config.wifi_pass) > 0);
                }

                std::string hasPass = passConfigured ? "YES" : "NO";
                std::string response = "CMD:CONTEXT|NET:" + netContext + "|PASS:" + hasPass;
                sendToClient(fd, response.c_str());
            }
            else if (message.find("CMD:LOGIN") == 0) {
                std::string pwd = extractValue(message, "PWD");
                if (checkPassword(pwd)) {
                    sendToClient(fd, "CMD:LOGIN_RES|STATUS:OK");
                } else {
                    sendToClient(fd, "CMD:LOGIN_RES|STATUS:FAIL");
                }
            }
            else if (message == "CMD:INFO") {
                std::string infoMsg = "CMD:INFO_RES";
                infoMsg += "|CNOME:" + std::string(StorageManager::config.device_name);
                infoMsg += "|SSID:" + std::string(StorageManager::config.wifi_ssid);
                infoMsg += "|PWD:" + std::string(StorageManager::config.wifi_pass);
                infoMsg += "|AUTH:" + std::string(StorageManager::config.use_internal_pass ? "1" : "0");
                infoMsg += "|TKN:" + std::string(StorageManager::config.internal_pass);
                infoMsg += "|DNOME:" + std::string(StorageManager::config.device_name);
                infoMsg += "|DTIPO:" + std::to_string(static_cast<int>(StorageManager::config.dev_type));
                infoMsg += "|DTEMP:" + std::to_string(StorageManager::config.timer_time_sec);
                
                sendToClient(fd, infoMsg.c_str());
            }
            else if (message == "CMD:NETLIST") {
                // O EventId::NET_LISTQRY foi removido da sua arquitetura enxuta.
                // Enviamos uma resposta mock para o HTML não travar no loading.
                std::string msg = "CMD:NETLIST_RES|LIST:<option value=''>Inserir rede manualmente</option>";
                sendToClient(fd, msg.c_str());
            }
            else if (message.find("CMD:CONFIG") == 0) {
                // Copia a configuração atual para alterar
                DispConfig nova_cfg = StorageManager::config;
                
                strncpy(nova_cfg.wifi_ssid, extractValue(message, "SSID").c_str(), sizeof(nova_cfg.wifi_ssid)-1);
                strncpy(nova_cfg.wifi_pass, extractValue(message, "PWD").c_str(), sizeof(nova_cfg.wifi_pass)-1);
                strncpy(nova_cfg.device_name, extractValue(message, "NOME").c_str(), sizeof(nova_cfg.device_name)-1);
                
                nova_cfg.use_internal_pass = (extractValue(message, "AUTH") == "1");
                strncpy(nova_cfg.internal_pass, extractValue(message, "TKN").c_str(), sizeof(nova_cfg.internal_pass)-1);
                
                std::string tipo = extractValue(message, "DTIPO");
                if (tipo == "1") nova_cfg.dev_type = DeviceType::ON_OFF;
                else if (tipo == "2") nova_cfg.dev_type = DeviceType::PULSE;
                else if (tipo == "3") nova_cfg.dev_type = DeviceType::TIMER;
                
                std::string tempo = extractValue(message, "DTEMP");
                nova_cfg.timer_time_sec = std::stoi(tempo.empty() ? "60" : tempo);

                // Dispara o evento de salvamento (o storage_manager salva e posta STO_CREDENTIALSAVED)
                EventBus::post(EventDomain::STORAGE, EventId::STO_CREDENTIALCHANGE, &nova_cfg, sizeof(DispConfig));
                sendToClient(fd, "CMD:CONFIG_RES|STATUS:OK");
            }
            else if (message == "alive") {
                std::lock_guard<std::mutex> lk(pending_mutex);
                pending_keep_fds.erase(fd);
            }
        }
        free(buf);
        return ret;
    }

    // --- Funções Auxiliares de Envio ---
    esp_err_t sendToClient(int fd, const char* message) {
        if (!ws_server || !message) return ESP_ERR_INVALID_ARG;
        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT;
        ws_pkt.payload = (uint8_t*)message;
        ws_pkt.len = strlen(message);
        return httpd_ws_send_frame_async(ws_server, fd, &ws_pkt);
    }

    void broadcastToAllClients(const char* message) {
        if (!message) return;
        std::lock_guard<std::mutex> lk(clients_mutex);
        for (const auto& client : ws_clients) sendToClient(client.fd, message);
    }

    // --- Callbacks do EventBus ---
    static void onStorageEvent(void*, esp_event_base_t, int32_t id, void* data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::STO_CREDENTIALSAVED) {
            // Reinicia o ESP32 após 1.5s para conectar na nova rede
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_restart();
        }
    }

    static void onWebEvent(void*, esp_event_base_t, int32_t id, void* data) {
        if (static_cast<EventId>(id) == EventId::WEB_STARTED && data) {
            httpd_handle_t* server_ptr = (httpd_handle_t*)data;
            start(*server_ptr);
        }
    }

    // --- Controle de Ciclo de Vida ---
    esp_err_t start(httpd_handle_t server) {
        if (!server || ws_registered) return ESP_FAIL;
        ws_server = server;
        ws_uri.uri = "/ws";
        ws_uri.method = HTTP_GET;
        ws_uri.handler = ws_handler;
        ws_uri.is_websocket = true;
        
        esp_err_t ret = httpd_register_uri_handler(server, &ws_uri);
        if (ret == ESP_OK) {
            ws_registered = true;
            esp_timer_create_args_t targs = {.callback = &keep_timer_cb, .name = "keepalive"};
            esp_timer_create(&targs, &keep_timer);
            esp_timer_start_periodic(keep_timer, KEEP_INTERVAL_MS * 1000);
        }
        return ret;
    }

    esp_err_t init() {
        EventBus::regHandler(EventDomain::WEB, &onWebEvent, nullptr);
        EventBus::regHandler(EventDomain::STORAGE, &onStorageEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::SOC_READY);
        return ESP_OK;
    }
}