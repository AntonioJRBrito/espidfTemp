#include "socket_manager.hpp"
#include <vector>

static const char* TAG = "SocketManager";

namespace SocketManager {
    // Separador de campos dos comandos: não pode ser digitado em inputs HTML.
    static constexpr char SEP = '\x1F';
    static constexpr size_t MAX_WS_FRAME = 191;
    static constexpr int MAX_LOGIN_FAILS = 5;
    static constexpr int64_t LOGIN_LOCK_US = 60LL * 1000000LL;
    struct SocketCmd {
        EventId id;
        int hd = -1;
        char payload[MAX_WS_FRAME + 1];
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
    // Estado do cliente único, protegido por client_mutex.
    static std::mutex client_mutex;
    static int active_fd = -1;
    static bool active_authed = false;
    static bool pending_keep_ack = false;
    static bool pending_commit_reboot = false;
    // Limite de tentativas de login (somente socket_task acessa).
    static int login_fails = 0;
    static int64_t login_locked_until = 0;

    esp_err_t sendToClient(int fd, const char* message) {
        if (!ws_server || !message || fd < 0) return ESP_ERR_INVALID_ARG;
        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT;
        ws_pkt.payload = reinterpret_cast<uint8_t*>(const_cast<char*>(message));
        ws_pkt.len = strlen(message);
        return httpd_ws_send_frame_async(ws_server, fd, &ws_pkt);
    }
    static void appendJsonString(std::string& out, const char* value) {
        out.push_back('"');
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(value ? value : ""); *p; ++p) {
            switch (*p) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '<':  out += "\\u003c"; break;
                case '>':  out += "\\u003e"; break;
                default:
                    if (*p < 0x20) {
                        char esc[8];
                        snprintf(esc, sizeof(esc), "\\u%04x", *p);
                        out += esc;
                    } else {
                        out.push_back(static_cast<char>(*p));
                    }
            }
        }
        out.push_back('"');
    }
    static std::vector<std::string> splitFields(const char* msg) {
        std::vector<std::string> fields;
        std::string current;
        for (const char* p = msg; *p; ++p) {
            if (*p == SEP) {
                fields.push_back(current);
                current.clear();
            } else {
                current.push_back(*p);
            }
        }
        fields.push_back(current);
        return fields;
    }
    static bool parseInt(const std::string& text, long min, long max, long& out) {
        if (text.empty() || text.size() > 6) return false;
        char* end = nullptr;
        long value = strtol(text.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || value < min || value > max) return false;
        out = value;
        return true;
    }
    static bool constantTimeEquals(const char* a, const char* b) {
        size_t la = strlen(a), lb = strlen(b);
        unsigned char diff = static_cast<unsigned char>(la != lb);
        size_t n = la > lb ? la : lb;
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = i < la ? static_cast<unsigned char>(a[i]) : 0;
            unsigned char cb = i < lb ? static_cast<unsigned char>(b[i]) : 0;
            diff |= static_cast<unsigned char>(ca ^ cb);
        }
        return diff == 0;
    }
    // Senha de acesso: a exclusiva, se ativada; senão a do Wi-Fi.
    static const char* expectedPassword() {
        return StorageManager::config.use_internal_pass ? StorageManager::config.internal_pass
                                                        : StorageManager::config.wifi_pass;
    }
    static bool loginRequired() { return expectedPassword()[0] != '\0'; }
    static bool isAuthed(int fd) {
        std::lock_guard<std::mutex> lk(client_mutex);
        return fd == active_fd && active_authed;
    }
    static void setAuthed(int fd, bool authed) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (fd == active_fd) active_authed = authed;
    }
    static bool isApConnection(int fd) { return NetManager::isApSocket(fd); }
    // Configurar o Wi-Fi sem login: só pelo AP e com o sensor fora da rede (primeira
    // configuração ou roteador trocado). Senhas nunca são enviadas ao cliente.
    static bool wifiSetupAllowed(int fd) {
        return isAuthed(fd) || (isApConnection(fd) && !StorageManager::disp_connected);
    }
    static void sendTelemetry(int fd) {
        if (fd < 0) return;
        char payload[112];
        snprintf(payload, sizeof(payload),
                 "TELEMETRY:{\"temp\":%d,\"hum\":%d,\"alarm\":%u,\"fault\":%d}",
                 StorageManager::state.temperature.load(),
                 StorageManager::state.humidity.load(),
                 StorageManager::state.alarm_state.load(),
                 StorageManager::state.sensor_fault.load() ? 1 : 0);
        sendToClient(fd, payload);
    }
    static void sendInfo(int fd) {
        const DispConfig& c = StorageManager::config;
        std::string json = "INFO:{\"dNome\":";
        appendJsonString(json, c.device_name);
        json += ",\"aModo\":\"" + std::to_string(static_cast<unsigned>(c.alarm_mode)) + "\"";
        json += ",\"aTemp\":\"" + std::to_string(static_cast<int>(c.alarm_temp)) + "\"";
        json += ",\"ssid\":";
        appendJsonString(json, c.wifi_ssid);
        json += ",\"useUserToken\":\"";
        json += c.use_internal_pass ? "1" : "0";
        json += "\",\"hasPassToken\":";
        json += c.internal_pass[0] ? "true" : "false";
        json += ",\"needLogin\":";
        json += loginRequired() ? "true" : "false";
        json += ",\"authed\":";
        json += isAuthed(fd) ? "true" : "false";
        json += ",\"central\":";
        appendJsonString(json, c.central_id);
        json += ",\"tempMin\":" + std::to_string(ALARM_TEMP_MIN);
        json += ",\"tempMax\":" + std::to_string(ALARM_TEMP_MAX);
        json += "}";
        sendToClient(fd, json.c_str());
    }
    static void setActiveClient(int fd) {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd != -1 && active_fd != fd && ws_server != nullptr) {
            ESP_LOGW(TAG, "Novo cliente [fd:%d] conectado. Encerrando anterior [fd:%d] via httpd", fd, active_fd);
            httpd_sess_trigger_close(ws_server, active_fd);
        }
        active_fd = fd;
        active_authed = false;  // Nunca herda autenticação de outro cliente ou de um fd reutilizado.
        pending_keep_ack = false;
    }
    static void closeActiveClient() {
        std::lock_guard<std::mutex> lk(client_mutex);
        if (active_fd != -1 && ws_server != nullptr) {
            ESP_LOGI(TAG, "[fd:%d] Solicitando fechamento seguro da sessão ao httpd", active_fd);
            httpd_sess_trigger_close(ws_server, active_fd);
        }
        active_fd = -1;
        active_authed = false;
        pending_keep_ack = false;
    }
    static void dropActiveClientLocked(const char* reason) {
        ESP_LOGW(TAG, "[fd:%d] %s", active_fd, reason);
        if (ws_server != nullptr) httpd_sess_trigger_close(ws_server, active_fd);
        active_fd = -1;
        active_authed = false;
        pending_keep_ack = false;
    }
    static void keep_timer_cb(void* arg) {
        bool reboot = false;
        {
            std::lock_guard<std::mutex> lk(client_mutex);
            if (active_fd == -1) {
                reboot = pending_commit_reboot;
            } else if (pending_keep_ack) {
                dropActiveClientLocked("Cliente inativo removido por falta de resposta Keep-Alive");
                reboot = pending_commit_reboot;
            } else if (sendToClient(active_fd, "KEEP") == ESP_OK) {
                pending_keep_ack = true;
            } else {
                dropActiveClientLocked("Falha de envio do keep-alive. Fechando cliente via httpd");
                reboot = pending_commit_reboot;
            }
            if (reboot) pending_commit_reboot = false;
        }
        // Fora do mutex e com timeout: o callback roda na task do esp_timer.
        if (reboot) {
            ESP_LOGW(TAG, "Cliente ausente com Wi-Fi pendente. Reiniciando hardware...");
            EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, pdMS_TO_TICKS(500));
        }
    }
    static void handleLogin(int fd, const std::vector<std::string>& f) {
        int64_t now = esp_timer_get_time();
        if (now < login_locked_until) {
            char msg[32];
            snprintf(msg, sizeof(msg), "LOGIN|LOCK:%lld", static_cast<long long>((login_locked_until - now) / 1000000LL + 1));
            sendToClient(fd, msg);
            return;
        }
        const char* pass = f.size() >= 2 ? f[1].c_str() : "";
        bool ok = !loginRequired() || constantTimeEquals(pass, expectedPassword());
        if (ok) {
            login_fails = 0;
            setAuthed(fd, true);
            ESP_LOGI(TAG, "[fd:%d] Login aceito", fd);
            sendToClient(fd, "LOGIN|OK");
            return;
        }
        ESP_LOGW(TAG, "[fd:%d] Login recusado", fd);
        if (++login_fails >= MAX_LOGIN_FAILS) {
            login_fails = 0;
            login_locked_until = now + LOGIN_LOCK_US;
            sendToClient(fd, "LOGIN|LOCK:60");
        } else {
            sendToClient(fd, "LOGIN|FAIL");
        }
    }
    static void handleSetWifi(int fd, const std::vector<std::string>& f) {
        if (f.size() != 3) { sendToClient(fd, "ERR|Comando inválido."); return; }
        const std::string& ssid = f[1];
        const std::string& pass = f[2];
        DispConfig req = {};
        if (ssid.empty() || ssid.size() >= sizeof(req.wifi_ssid)) {
            sendToClient(fd, "WIFI_STATUS|FAIL");
            return;
        }
        // WPA2: 8 a 63 caracteres (ou 64 hex); vazio apenas para rede aberta.
        if (!pass.empty() && (pass.size() < 8 || pass.size() >= sizeof(req.wifi_pass))) {
            sendToClient(fd, "ERR|A senha do Wi-Fi deve ter de 8 a 64 caracteres.");
            sendToClient(fd, "WIFI_STATUS|FAIL");
            return;
        }
        memcpy(req.wifi_ssid, ssid.data(), ssid.size());
        memcpy(req.wifi_pass, pass.data(), pass.size());
        ESP_LOGI(TAG, "Recebido SET_WIFI no WS. Solicitando teste ao NetManager via SOCKET.");
        EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYCONNECT, &req, sizeof(DispConfig), portMAX_DELAY);
    }
    static void handleSetDev(int fd, const std::vector<std::string>& f) {
        if (f.size() != 6) { sendToClient(fd, "ERR|Comando inválido."); return; }
        DispConfig req = StorageManager::config;
        long mode = 0, temp = 0, use_token = 0;
        if (!StorageManager::isValidDeviceName(f[1].c_str())) {
            sendToClient(fd, "ERR|Nome inválido: use até 31 bytes, sem \" \\ : | < > & '.");
            return;
        }
        if (!parseInt(f[2], 0, 2, mode) || !parseInt(f[3], ALARM_TEMP_MIN, ALARM_TEMP_MAX, temp) ||
            !parseInt(f[4], 0, 1, use_token)) {
            sendToClient(fd, "ERR|Valores de alarme inválidos.");
            return;
        }
        const std::string& new_pass = f[5];
        if (new_pass.size() >= sizeof(req.internal_pass)) {
            sendToClient(fd, "ERR|A senha exclusiva deve ter no máximo 64 caracteres.");
            return;
        }
        memset(req.device_name, 0, sizeof(req.device_name));
        memcpy(req.device_name, f[1].data(), f[1].size());
        req.alarm_mode = static_cast<AlarmMode>(mode);
        req.alarm_temp = static_cast<int8_t>(temp);
        req.use_internal_pass = (use_token == 1);
        if (!new_pass.empty()) {  // Vazio = manter a senha exclusiva atual.
            memset(req.internal_pass, 0, sizeof(req.internal_pass));
            memcpy(req.internal_pass, new_pass.data(), new_pass.size());
        }
        if (req.use_internal_pass && req.internal_pass[0] == '\0') {
            sendToClient(fd, "ERR|A senha exclusiva não pode ficar em branco.");
            return;
        }
        ESP_LOGI(TAG, "Recebido SET_DEV no WS. Solicitando gravação ao StorageManager via SOCKET.");
        EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVNEEDCHANGE, &req, sizeof(DispConfig), portMAX_DELAY);
    }
    static void parse_ws_message(int fd, const char* msg) {
        std::vector<std::string> f = splitFields(msg);
        const std::string& cmd = f[0];
        if (cmd == "ALIVE") {
            std::lock_guard<std::mutex> lk(client_mutex);
            if (fd == active_fd) pending_keep_ack = false;
            return;
        }
        if (cmd == "HOST") {
            bool ap = isApConnection(fd);
            const char* context = !ap ? "STA" : (StorageManager::disp_connected ? "AP:C" : "AP:NC");
            if (!loginRequired()) setAuthed(fd, true);  // Sem senha definida (primeira configuração).
            ESP_LOGI(TAG, "[fd:%d] Contexto do cliente: '%s'", fd, context);
            sendToClient(fd, context);
            sendInfo(fd);
            sendTelemetry(fd);
            if (strcmp(context, "AP:NC") == 0) {
                EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYSCAN, nullptr, 0, portMAX_DELAY);
            }
            return;
        }
        if (cmd == "LOGIN") { handleLogin(fd, f); return; }
        if (cmd == "SCAN_WIFI" || cmd == "SET_WIFI") {
            if (!wifiSetupAllowed(fd)) { sendToClient(fd, "ERR|AUTH"); return; }
            if (cmd == "SCAN_WIFI") {
                EventBus::post(EventDomain::SOCKET, EventId::SOC_TRYSCAN, nullptr, 0, portMAX_DELAY);
            } else {
                handleSetWifi(fd, f);
            }
            return;
        }
        // Daqui em diante, somente com login.
        if (!isAuthed(fd)) {
            ESP_LOGW(TAG, "[fd:%d] Comando '%s' recusado sem autenticação", fd, cmd.c_str());
            sendToClient(fd, "ERR|AUTH");
            return;
        }
        if (cmd == "SET_DEV") {
            handleSetDev(fd, f);
        } else if (cmd == "FORGET_CENTRAL") {
            StorageManager::setPairedCentral("");
            strcpy(StorageManager::central_ip, "0.0.0.0");  // O próximo anúncio refaz o pareamento.
            sendInfo(fd);
        } else if (cmd == "FRM") {
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido FRM. Solicitando lista de firmwares.", fd);
            OtaManager::listFirmwareAsync(fd);
        } else if (cmd == "OTA" && f.size() == 2) {
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido OTA para o arquivo: %s", fd, f[1].c_str());
            OtaManager::downloadFirmwareAsync(f[1], fd);
        } else if (cmd == "RST") {
            ESP_LOGI(TAG, "[fd:%d] Recebido pedido RST. Iniciando Factory Reset.", fd);
            OtaManager::factoryAsync(fd);
        } else {
            ESP_LOGW(TAG, "[fd:%d] Comando desconhecido", fd);
        }
    }
    // Navegadores sempre enviam Origin no WebSocket: deve ser a própria página do sensor.
    static bool sameOrigin(httpd_req_t* req) {
        char origin[96] = {};
        char host[64] = {};
        if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK) {
            return httpd_req_get_hdr_value_len(req, "Origin") == 0;
        }
        if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
        return strncmp(origin, "http://", 7) == 0 && strcmp(origin + 7, host) == 0;
    }
    static esp_err_t ws_handler(httpd_req_t *req) {
        int fd = httpd_req_to_sockfd(req);
        if (req->method == HTTP_GET) {
            if (!sameOrigin(req)) {
                ESP_LOGW(TAG, "WebSocket recusado: Origin diferente do sensor (fd=%d)", fd);
                return ESP_FAIL;
            }
            setActiveClient(fd);
            ESP_LOGI(TAG, "Handshake WS aceito no FD: %d", fd);
            return ESP_OK;
        }
        {
            std::lock_guard<std::mutex> lk(client_mutex);
            if (fd != active_fd) return ESP_FAIL;  // Cliente substituído por outro.
        }
        httpd_ws_frame_t ws_pkt;
        memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));
        ws_pkt.type = HTTPD_WS_TYPE_TEXT;
        esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
        if (ret != ESP_OK || ws_pkt.len == 0) return ret;
        if (ws_pkt.len > MAX_WS_FRAME) {
            ESP_LOGW(TAG, "[fd:%d] Frame WebSocket grande demais (%u bytes)", fd, static_cast<unsigned>(ws_pkt.len));
            return ESP_FAIL;
        }
        SocketCmd cmd;
        cmd.id = EventId::NONE;
        cmd.hd = fd;
        ws_pkt.payload = reinterpret_cast<uint8_t*>(cmd.payload);
        ret = httpd_ws_recv_frame(req, &ws_pkt, MAX_WS_FRAME);
        if (ret != ESP_OK) return ret;
        cmd.payload[ws_pkt.len] = '\0';
        if (strlen(cmd.payload) != ws_pkt.len) return ESP_OK;  // Byte nulo embutido: descarta.
        if (xQueueSend(socket_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "[fd:%d] Fila do socket cheia; comando descartado", fd);
        }
        return ESP_OK;
    }
    static void register_ws() {
        if (ws_server == nullptr || ws_registered) return;
        ws_uri.uri = "/ws";
        ws_uri.method = HTTP_GET;
        ws_uri.handler = ws_handler;
        ws_uri.user_ctx = nullptr;
        ws_uri.is_websocket = true;
        if (httpd_register_uri_handler(ws_server, &ws_uri) != ESP_OK) return;
        ws_registered = true;
        esp_timer_create_args_t targs = {
            .callback = &keep_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ws_keepalive",
            .skip_unhandled_events = true
        };
        esp_timer_create(&targs, &keep_timer);
        esp_timer_start_periodic(keep_timer, KEEP_INTERVAL_MS * 1000);
        ESP_LOGI(TAG, "WebSocket registrado em /ws (Modelo: Cliente Único, Keep-Alive 15s)");
    }
    static int currentClient() {
        std::lock_guard<std::mutex> lk(client_mutex);
        return active_fd;
    }
    static void socket_task(void* arg) {
        SocketCmd cmd;
        while (true) {
            if (xQueueReceive(socket_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
            switch (cmd.id) {
                case EventId::WEB_STARTED:
                    register_ws();
                    break;
                case EventId::NET_SCANCOMPLETE: {
                    char msg_buffer[1024] = {0};
                    NetManager::get_scan_results(msg_buffer, sizeof(msg_buffer));
                    sendToClient(currentClient(), msg_buffer);
                    break;
                }
                case EventId::STO_DEVSAVED:
                    {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        pending_commit_reboot = false;
                    }
                    sendToClient(currentClient(), "DEV_STATUS|OK");
                    vTaskDelay(pdMS_TO_TICKS(1000));  // Dá tempo da mensagem chegar antes do reinício.
                    EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
                    break;
                case EventId::STO_RESETCOMPLETE:
                    sendToClient(currentClient(), "sendFabricaOK");
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    EventBus::post(EventDomain::SOCKET, EventId::SOC_DEVSAVED, nullptr, 0, portMAX_DELAY);
                    break;
                case EventId::STO_WIFISAVED:
                    {
                        std::lock_guard<std::mutex> lk(client_mutex);
                        pending_commit_reboot = true;
                    }
                    sendToClient(currentClient(), "WIFI_STATUS|OK");
                    break;
                case EventId::NET_CONNECTFAIL:
                    sendToClient(currentClient(), "WIFI_STATUS|FAIL");
                    break;
                case EventId::NONE:
                    if (cmd.hd >= 0 && cmd.payload[0] != '\0') {
                        parse_ws_message(cmd.hd, cmd.payload);
                    }
                    break;
                default:
                    break;
            }
        }
    }
    // Handler de event loop: filtra o que interessa e nunca bloqueia indefinidamente.
    static void socket_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        SocketCmd cmd;
        cmd.id = static_cast<EventId>(id);
        switch (cmd.id) {
            case EventId::WEB_STARTED:
                if (event_data == nullptr) return;
                ws_server = *static_cast<httpd_handle_t*>(event_data);
                break;
            case EventId::NET_SCANCOMPLETE:
            case EventId::STO_DEVSAVED:
            case EventId::STO_RESETCOMPLETE:
            case EventId::STO_WIFISAVED:
            case EventId::NET_CONNECTFAIL:
                break;
            default:
                return;
        }
        if (xQueueSend(socket_queue, &cmd, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGE(TAG, "Fila do socket cheia; evento %d descartado", static_cast<int>(id));
        }
    }
    static void onDeviceEvent(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        EventId evt = static_cast<EventId>(id);
        if (evt == EventId::DEV_TEMPCHANGE || evt == EventId::DEV_HUMCHANGE ||
            evt == EventId::DEV_ALARMCHANGE || evt == EventId::DEV_FAULTCHANGE) {
            sendTelemetry(currentClient());
        }
    }
    void broadcastToAllClients(const char* message) {
        sendToClient(currentClient(), message);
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
