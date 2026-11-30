#include "socket_manager.hpp"

static const char* TAG = "SocketManager";

namespace SocketManager {
    struct SocketCmd {
        EventId id;
        int hd = -1;
        char payload[128];
        SocketCmd() : id(EventId::NONE) {
            payload[0] = '\0';
        }
    };

    static QueueHandle_t socket_queue = nullptr;
    static httpd_handle_t ws_server = nullptr;
    static bool ws_registered = false;
    static httpd_uri_t ws_uri;
    static const int64_t KEEP_INTERVAL_MS = 15 * 1000;
    static esp_timer_handle_t keep_timer = nullptr;
    static int active_fd = -1;
    static bool pending_keep_ack = false;
    static std::mutex client_mutex;
    static bool pending_commit_reboot = false;

    esp_err_t sendToClient(int fd, const char* message) {
        if (!ws_server || !message || fd == -1) return ESP_ERR_INVALID_ARG;
        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT;
        ws_pkt.payload = reinterpret_cast<uint8_t*>(const_cast<char*>(message));
        ws_pkt.len = strlen(message);
        return httpd_ws_send_frame_async(ws_server, fd, &ws_pkt);
    }

    static void sendTelemetryLocked(int fd) {
        if (fd < 0) return;
        char payload[96];
        snprintf(payload, sizeof(payload),
                 "TELEMETRY:{\"temp\":%d,\"hum\":%d,\"alarm\":%u}",
                 StorageManager::state.temperature,
                 StorageManager::state.humidity,
                 StorageManager::state.alarm_state);
        sendToClient(fd, payload);
    }

    void broadcastToAllClients(const char* message) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd != -1) {
            sendToClient(active_fd, message);
        }
    }

    static void closeActiveClient() {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd != -1 && ws_server != nullptr) {
            ESP_LOGI(TAG, "[fd:%d] Solicitando fechamento seguro da sessão ao httpd", active_fd);
            httpd_sess_trigger_close(ws_server, active_fd);
            active_fd = -1;
        }
        pending_keep_ack = false;
    }

    static void setActiveClient(int fd) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd != -1 && active_fd != fd && ws_server != nullptr) {
            ESP_LOGW(TAG, "Novo cliente [fd:%d] conectado. Encerrando anterior [fd:%d] via httpd", fd, active_fd);
            httpd_sess_trigger_close(ws_server, active_fd);
        }
        active_fd = fd;
        pending_keep_ack = false;
    }

    static void keep_timer_cb(void* arg) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd == -1) {
            if (pending_commit_reboot) {
                ESP_LOGW(TAG, "Cliente ausente com Wi-Fi pendente. Reiniciando hardware...");
                EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
            }
            return;
        }
        if (pending_keep_ack) {
            ESP_LOGW(TAG, "[fd:%d] Cliente inativo removido por falta de resposta Keep-Alive", active_fd);
            if (ws_server != nullptr) httpd_sess_trigger_close(ws_server, active_fd);
            active_fd = -1;
            pending_keep_ack = false;
            
            if (pending_commit_reboot) EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
            return;
        }
        if (sendToClient(active_fd, "KEEP") == ESP_OK) {
            pending_keep_ack = true;
        } else {
            ESP_LOGE(TAG, "[fd:%d] Falha de envio do keep-alive. Fechando cliente via httpd", active_fd);
            if (ws_server != nullptr) httpd_sess_trigger_close(ws_server, active_fd);
            active_fd = -1;
            pending_keep_ack = false;
            
            if (pending_commit_reboot) EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
        }
    }

    static std::string getSocketContext(int fd) {
        struct sockaddr_storage addr;
        socklen_t addr_len = sizeof(addr);
        if (getpeername(fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) == 0) {
            char ipstr[INET6_ADDRSTRLEN] = {0};
            if (addr.ss_family == AF_INET) {
                struct sockaddr_in *s = reinterpret_cast<struct sockaddr_in*>(&addr);
                inet_ntop(AF_INET, &s->sin_addr, ipstr, sizeof(ipstr));
            } 
            else if (addr.ss_family == AF_INET6) {
                struct sockaddr_in6 *s = reinterpret_cast<struct sockaddr_in6*>(&addr);
                inet_ntop(AF_INET6, &s->sin6_addr, ipstr, sizeof(ipstr));
            }
            ESP_LOGI(TAG, "[fd:%d] IP do cliente resolvido: %s", fd, ipstr);
            if (strstr(ipstr, "192.168.4.") != nullptr) {
                return StorageManager::disp_connected ? "AP:C" : "AP:NC";
            }
        } else {
            ESP_LOGE(TAG, "[fd:%d] Falha no getpeername", fd);
        }
        return "STA";
    }

    static void parse_ws_message(int fd, char* msg) {
        std::string message(msg);
        if (message == "ALIVE") {
            std::lock_guard<std::mutex> lk(client_mutex);
            pending_keep_ack = false;
        }
        else if (message.rfind("HOST", 0) == 0) {
            std::string context = getSocketContext(fd);
            ESP_LOGI(TAG, "[fd:%d] Resposta enviada ao cliente: '%s'", fd, context.c_str());
            sendToClient(fd, context.c_str());

            char info_buf[512];
            snprintf(info_buf, sizeof(info_buf), 
                "INFO:{\"dNome\":\"%s\",\"aModo\":\"%u\",\"aTemp\":\"%d\",\"passToken\":\"%s\",\"pass\":\"%s\",\"ssid\":\"%s\",\"useUserToken\":\"%d\"}",
                StorageManager::config.device_name,
                static_cast<uint8_t>(StorageManager::config.alarm_mode),
                StorageManager::config.alarm_temp,
                StorageManager::config.internal_pass,
                StorageManager::config.wifi_pass,
                StorageManager::config.wifi_ssid,
                StorageManager::config.use_internal_pass ? 1 : 0
            );
            ESP_LOGI(TAG, "[fd:%d] Enviando pacote INFO automático", fd);
            sendToClient(fd, info_buf);
            sendTelemetryLocked(fd);

            if (context == "AP:NC") {
                ESP_LOGI(TAG, "Contexto %s. Solicitando varredura via SOCKET domain.", context.c_str());
                EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYSCAN, nullptr, 0, portMAX_DELAY);
            }
        }
        else if (message.rfind("SCAN_WIFI", 0) == 0) {
            ESP_LOGI(TAG, "Solicitando varredura via SOCKET domain.");
            EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYSCAN, nullptr, 0, portMAX_DELAY);
        }
        else if (message.rfind("SET_WIFI|", 0) == 0) {
            DispConfig req = {};
            char* token = strtok(msg + 9, "|");
            if (token) strncpy(req.wifi_ssid, token, sizeof(req.wifi_ssid) - 1);
            token = strtok(nullptr, "|");
            if (token) strncpy(req.wifi_pass, token, sizeof(req.wifi_pass) - 1);

            ESP_LOGI(TAG, "Recebido SET_WIFI no WS. Solicitando teste ao NetManager via SOCKET.");
            EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYCONNECT, &req, sizeof(DispConfig), portMAX_DELAY);
        }
        else if (message.rfind("SET_DEV|", 0) == 0) {
            DispConfig req = StorageManager::config;
            char* token = strtok(msg + 8, "|");

            // Formato esperado do index.html: SET_DEV|nome|aModo|aTemp|useToken|pass1
            if (token) {
                strncpy(req.device_name, token, sizeof(req.device_name) - 1);
                req.device_name[sizeof(req.device_name) - 1] = '\0';
            }
            if ((token = strtok(nullptr, "|"))) {
                int mode_val = atoi(token);
                if (mode_val >= 0 && mode_val <= 2) {
                    req.alarm_mode = static_cast<AlarmMode>(mode_val);
                }
            }
            if ((token = strtok(nullptr, "|"))) {
                req.alarm_temp = static_cast<int8_t>(atoi(token));
            }
            if ((token = strtok(nullptr, "|"))) {
                req.use_internal_pass = (atoi(token) != 0);
            }
            if ((token = strtok(nullptr, "|"))) {
                strncpy(req.internal_pass, token, sizeof(req.internal_pass) - 1);
                req.internal_pass[sizeof(req.internal_pass) - 1] = '\0';
            }

            ESP_LOGI(TAG, "Recebido SET_DEV no WS. Solicitando gravação ao StorageManager via SOCKET.");
            EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVNEEDCHANGE, &req, sizeof(DispConfig), portMAX_DELAY);
        }
        else if (message == "FRM") {
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido FRM. Solicitando lista de firmwares.", fd);
            OtaManager::listFirmwareAsync(fd);
        }
        else if (message.rfind("OTA:", 0) == 0) {
            std::string filename = message.substr(4);
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido OTA para o ficheiro: %s", fd, filename.c_str());
            OtaManager::downloadFirmwareAsync(filename, fd);
        }
        else if (message == "RST") {
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido RST. Iniciando Factory Reset.", fd);
            OtaManager::factoryAsync(fd);
        }
    }

    static esp_err_t ws_handler(httpd_req_t *req) {
        int fd = httpd_req_to_sockfd(req);
        setActiveClient(fd);

        if (req->method == HTTP_GET) {
            ESP_LOGI(TAG, "Handshake WS aceito no FD: %d", fd);
            return ESP_OK;
        }
        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT;
        esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
        if (ret != ESP_OK || ws_pkt.len == 0) return ret;
        uint8_t* buf = static_cast<uint8_t*>(calloc(1, ws_pkt.len + 1));
        if (!buf) return ESP_ERR_NO_MEM;
        ws_pkt.payload = buf;
        ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
        if (ret == ESP_OK) {
            buf[ws_pkt.len] = '\0';
            SocketCmd cmd;
            cmd.id = EventId::NONE;
            cmd.hd = fd;
            strncpy(cmd.payload, reinterpret_cast<char*>(buf), sizeof(cmd.payload) - 1);
            xQueueSend(socket_queue, &cmd, portMAX_DELAY);
        }
        free(buf);
        return ret;
    }

    static void socket_task(void* arg) {
        SocketCmd cmd;
        while (true) {
            if (xQueueReceive(socket_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                switch (static_cast<uint32_t>(cmd.id)) {
                    case static_cast<uint32_t>(EventId::WEB_STARTED): {
                        if (ws_server != nullptr && !ws_registered) {
                            ws_uri.uri = "/ws";
                            ws_uri.method = HTTP_GET;
                            ws_uri.handler = ws_handler;
                            ws_uri.user_ctx = nullptr;
                            ws_uri.is_websocket = true;
                            esp_err_t ret = httpd_register_uri_handler(ws_server, &ws_uri);
                            if (ret == ESP_OK) {
                                ws_registered = true;
                                esp_timer_create_args_t targs = {
                                    .callback = &keep_timer_cb,
                                    .arg = nullptr,
                                    .dispatch_method = ESP_TIMER_TASK,
                                    .name = "ws_keepalive",
                                    .skip_unhandled_events = false
                                };
                                esp_timer_create(&targs, &keep_timer);
                                esp_timer_start_periodic(keep_timer, KEEP_INTERVAL_MS * 1000);
                                ESP_LOGI(TAG, "WebSocket registrado em /ws (Modelo: Cliente Único, Keep-Alive 15s)");
                            }
                        }
                        break;
                    }
                    case static_cast<uint32_t>(EventId::NET_SCANCOMPLETE): {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        char msg_buffer[1024] = {0};
                        NetManager::get_scan_results(msg_buffer, sizeof(msg_buffer));
                        sendToClient(active_fd, msg_buffer);
                        break;
                    }
                    case static_cast<uint32_t>(EventId::STO_DEVSAVED): {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        pending_commit_reboot = false;
                        sendToClient(active_fd, "DEV_STATUS|OK");
                        vTaskDelay(pdMS_TO_TICKS(1000));
                        EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
                        break;
                    }
                    case static_cast<uint32_t>(EventId::STO_WIFISAVED): {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        pending_commit_reboot = true;
                        sendToClient(active_fd, "WIFI_STATUS|OK");
                        break;
                    }
                    case static_cast<uint32_t>(EventId::NET_CONNECTFAIL): {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        sendToClient(active_fd, "WIFI_STATUS|FAIL");
                        break;
                    }
                    default: {
                        if (cmd.hd >= 0 && strlen(cmd.payload) > 0) {
                            parse_ws_message(cmd.hd, cmd.payload);
                        }
                        break;
                    }
                }
            }
        }
    }

    static void socket_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        SocketCmd cmd;
        cmd.id = static_cast<EventId>(id);
        if (cmd.id == EventId::WEB_STARTED && event_data != nullptr) {
            httpd_handle_t* server_ptr = static_cast<httpd_handle_t*>(event_data);
            ws_server = *server_ptr;
        }
        xQueueSend(socket_queue, &cmd, portMAX_DELAY);
    }

    static void onDeviceEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::DEV_TEMPCHANGE ||
            evt == EventId::DEV_HUMCHANGE  ||
            evt == EventId::DEV_ALARMCHANGE) {
            std::lock_guard<std::mutex> lk(client_mutex);
            sendTelemetryLocked(active_fd);
        }
    }

    esp_err_t stop() {
        if (keep_timer) {
            esp_timer_stop(keep_timer);
            esp_timer_delete(keep_timer);
            keep_timer = nullptr;
        }
        closeActiveClient();
        ws_registered = false;
        ws_server = nullptr;
        return ESP_OK;
    }

    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando SocketManager...");
        socket_queue = xQueueCreate(8, sizeof(SocketCmd));
        xTaskCreate(socket_task, "socket_task", 4096, nullptr, 3, nullptr);
        EventBus::regHandler(EventDomain::WEB, socket_event_handler, nullptr);
        EventBus::regHandler(EventDomain::STORAGE, socket_event_handler, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, socket_event_handler, nullptr);
        EventBus::regHandler(EventDomain::DEVICE, onDeviceEvent, nullptr);
        EventBus::post(EventDomain::READY, EventId::SOC_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}