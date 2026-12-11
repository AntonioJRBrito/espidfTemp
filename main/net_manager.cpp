#include "net_manager.hpp"
#include "esp_timer.h"
#include "lwip/sockets.h"

static const char* TAG = "NetManager";
static constexpr uint8_t MAX_TEST_RETRIES = 3;
static constexpr uint32_t TEST_RETRY_DELAY_MS = 1000;
static constexpr uint32_t BACKOFF_MIN_MS = 2000;
static constexpr uint32_t BACKOFF_MAX_MS = 60000;
namespace NetManager {
    // Operações tratadas pela net_task. EXT = evento do EventBus (campo id).
    enum class NetOp : uint8_t { EXT, WIFI_DISCONNECTED, WIFI_GOT_IP, WIFI_SCAN_DONE, RECONNECT };
    struct NetCmd {
        NetOp op = NetOp::EXT;
        EventId id = EventId::NONE;
        uint8_t reason = 0;
        esp_ip4_addr_t ip = {};
        DispConfig config;
    };
    static QueueHandle_t net_queue = nullptr;
    static esp_netif_t* netif_ap = nullptr;
    static esp_netif_t* netif_sta = nullptr;
    static esp_timer_handle_t reconnect_timer = nullptr;
    static dns_server_handle_t dns_handle = nullptr;
    // Estado abaixo: acessado somente pela net_task.
    static bool is_testing_new_credentials = false;
    static uint8_t test_retry_count = 0;
    static DispConfig test_config;
    static bool scanning = false;
    static bool sta_connected = false;
    static uint32_t backoff_ms = BACKOFF_MIN_MS;
    static char scan_results_buffer[1024] = "LIST:";
    static std::mutex scan_buffer_mutex;

    void get_scan_results(char* dest, size_t max_len) {
        if (!dest || max_len == 0) return;
        std::lock_guard<std::mutex> lock(scan_buffer_mutex);
        strncpy(dest, scan_results_buffer, max_len - 1);
        dest[max_len - 1] = '\0';
    }
    bool isApLocalAddress(uint32_t addr) {
        esp_netif_ip_info_t info = {};
        if (!netif_ap || esp_netif_get_ip_info(netif_ap, &info) != ESP_OK) return false;
        return info.ip.addr != 0 && info.ip.addr == addr;
    }
    // A conexão chegou pelo SoftAP? Usa o endereço local do socket, não a faixa de IP do cliente.
    bool isApSocket(int fd) {
        struct sockaddr_storage addr;
        socklen_t addr_len = sizeof(addr);
        if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) != 0) return false;
        if (addr.ss_family == AF_INET) {
            return isApLocalAddress(reinterpret_cast<struct sockaddr_in*>(&addr)->sin_addr.s_addr);
        }
        if (addr.ss_family == AF_INET6) {  // IPv4 mapeado em IPv6 (::ffff:a.b.c.d)
            return isApLocalAddress(reinterpret_cast<struct sockaddr_in6*>(&addr)->sin6_addr.un.u32_addr[3]);
        }
        return false;
    }
    void get_ap_ip(char* dest, size_t max_len) {
        esp_netif_ip_info_t info = {};
        if (netif_ap && esp_netif_get_ip_info(netif_ap, &info) == ESP_OK && info.ip.addr != 0) {
            snprintf(dest, max_len, IPSTR, IP2STR(&info.ip));
        } else {
            snprintf(dest, max_len, "192.168.4.1");
        }
    }
    static bool has_saved_ssid() { return StorageManager::config.wifi_ssid[0] != '\0'; }
    static void configure_mdns() {
        mdns_free();
        esp_err_t err = mdns_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao inicializar mDNS: %s", esp_err_to_name(err));
            return;
        }
        std::string host = StorageManager::hostnameFromName(StorageManager::config.device_name);
        mdns_hostname_set(host.c_str());
        mdns_instance_name_set(StorageManager::config.device_name);
        mdns_service_add(StorageManager::config.device_name, "_http", "_tcp", 80, nullptr, 0);
        ESP_LOGI(TAG, "mDNS configurado: %s.local", host.c_str());
    }
    static void set_sta_config(const char* ssid, const char* pass) {
        wifi_config_t sta_config = {};
        strncpy(reinterpret_cast<char*>(sta_config.sta.ssid), ssid, sizeof(sta_config.sta.ssid));
        strncpy(reinterpret_cast<char*>(sta_config.sta.password), pass, sizeof(sta_config.sta.password));
        sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        if (err != ESP_OK) ESP_LOGE(TAG, "Falha ao configurar STA: %s", esp_err_to_name(err));
    }
    static void schedule_reconnect(uint32_t delay_ms) {
        if (!reconnect_timer) return;
        esp_timer_stop(reconnect_timer);
        esp_timer_start_once(reconnect_timer, static_cast<uint64_t>(delay_ms) * 1000ULL);
    }
    static void schedule_reconnect_backoff() {
        ESP_LOGW(TAG, "Nova tentativa de conexão em %lu s", static_cast<unsigned long>(backoff_ms / 1000));
        schedule_reconnect(backoff_ms);
        backoff_ms = (backoff_ms * 2 > BACKOFF_MAX_MS) ? BACKOFF_MAX_MS : backoff_ms * 2;
    }
    static void reconnect_timer_cb(void*) {
        NetCmd cmd;
        cmd.op = NetOp::RECONNECT;
        if (net_queue) xQueueSend(net_queue, &cmd, 0);
    }
    static void restart_device() {
        esp_wifi_deauth_sta(0);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_set_mode(WIFI_MODE_STA);
        vTaskDelay(pdMS_TO_TICKS(15000));
        ESP_LOGW(TAG, "Reiniciando agora!");
        esp_restart();
    }
    static void start_wifi_ap_sta() {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        // As credenciais ficam só na NVS do sensor; o driver não guarda testes que falharam.
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        wifi_config_t ap_config = {};
        size_t name_len = strnlen(StorageManager::config.device_name, sizeof(ap_config.ap.ssid));
        memcpy(ap_config.ap.ssid, StorageManager::config.device_name, name_len);
        ap_config.ap.ssid_len = name_len;
        ap_config.ap.channel = 1;
        ap_config.ap.authmode = WIFI_AUTH_OPEN;
        ap_config.ap.max_connection = 4;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
        if (has_saved_ssid()) {
            set_sta_config(StorageManager::config.wifi_ssid, StorageManager::config.wifi_pass);
        }
        ESP_ERROR_CHECK(esp_wifi_start());
        configure_mdns();
        if (has_saved_ssid()) {
            esp_wifi_connect();
        }
        EventBus::post(EventDomain::NETWORK, EventId::NET_IFOK, nullptr, 0, portMAX_DELAY);
    }
    static void publish_scan_list(const char* list) {
        {
            std::lock_guard<std::mutex> lock(scan_buffer_mutex);
            snprintf(scan_results_buffer, sizeof(scan_results_buffer), "%s", list);
        }
        EventBus::post(EventDomain::NETWORK, EventId::NET_SCANCOMPLETE, nullptr, 0, portMAX_DELAY);
    }
    static void start_wifi_scan() {
        if (scanning) return;
        if (is_testing_new_credentials) {
            ESP_LOGW(TAG, "Varredura ignorada: teste de credenciais em andamento.");
            return;
        }
        scanning = true;
        if (!sta_connected) {
            // Enquanto o STA tenta conectar o driver recusa a varredura (ESP_ERR_WIFI_STATE).
            if (reconnect_timer) esp_timer_stop(reconnect_timer);
            esp_wifi_disconnect();
        }
        wifi_scan_config_t scan_config = {};
        scan_config.show_hidden = false;
        scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
        scan_config.scan_time.active.min = 100;
        scan_config.scan_time.active.max = 500;
        ESP_LOGI(TAG, "Iniciando varredura de redes Wi-Fi");
        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < 5; ++attempt) {
            err = esp_wifi_scan_start(&scan_config, false);
            if (err != ESP_ERR_WIFI_STATE) break;
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao iniciar varredura Wi-Fi: %s", esp_err_to_name(err));
            scanning = false;
            publish_scan_list("LIST:");
            if (!sta_connected && has_saved_ssid()) schedule_reconnect(TEST_RETRY_DELAY_MS);
        }
    }
    static bool ssid_is_printable(const char* ssid) {
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(ssid); *p; ++p) {
            if (*p < 0x20 || *p == 0x7F) return false;
        }
        return true;
    }
    static void handle_scan_done() {
        char list[sizeof(scan_results_buffer)] = "LIST:";
        uint16_t ap_count = 0;
        esp_wifi_scan_get_ap_num(&ap_count);
        ESP_LOGI(TAG, "Scan Completo! Encontradas %d redes.", ap_count);
        uint16_t max_aps = (ap_count > 40) ? 40 : ap_count;
        wifi_ap_record_t* ap_records = max_aps ? static_cast<wifi_ap_record_t*>(malloc(sizeof(wifi_ap_record_t) * max_aps)) : nullptr;
        if (ap_records && esp_wifi_scan_get_ap_records(&max_aps, ap_records) == ESP_OK) {
            int unique_count = 0;
            for (int i = 0; i < max_aps; i++) {
                const char* ssid = reinterpret_cast<const char*>(ap_records[i].ssid);
                if (ssid[0] == '\0' || !ssid_is_printable(ssid)) continue;
                bool duplicate = false;
                for (int j = 0; j < i && !duplicate; j++) {
                    duplicate = strcmp(reinterpret_cast<const char*>(ap_records[j].ssid), ssid) == 0;
                }
                if (duplicate) continue;
                size_t used = strlen(list);
                if (used + strlen(ssid) + 2 > sizeof(list)) break;
                list[used] = '\x1F';
                strcpy(list + used + 1, ssid);
                unique_count++;
            }
            ESP_LOGI(TAG, "Filtro aplicado: %d SSIDs únicos adicionados à lista.", unique_count);
        } else {
            esp_wifi_clear_ap_list();
        }
        free(ap_records);
        scanning = false;
        publish_scan_list(list);
        if (!sta_connected && has_saved_ssid()) {
            backoff_ms = BACKOFF_MIN_MS;
            schedule_reconnect(TEST_RETRY_DELAY_MS);
        }
    }
    static void try_connect_new_wifi(const DispConfig& req_config) {
        if (scanning) {
            ESP_LOGW(TAG, "Teste de Wi-Fi recusado: varredura em andamento.");
            EventBus::post(EventDomain::NETWORK, EventId::NET_CONNECTFAIL, nullptr, 0, portMAX_DELAY);
            return;
        }
        is_testing_new_credentials = true;
        test_retry_count = 0;
        memcpy(&test_config, &req_config, sizeof(DispConfig));
        if (reconnect_timer) esp_timer_stop(reconnect_timer);
        esp_wifi_disconnect();
        set_sta_config(req_config.wifi_ssid, req_config.wifi_pass);
        esp_wifi_connect();
        ESP_LOGI(TAG, "Iniciando teste de conexão na rede: %s", req_config.wifi_ssid);
    }
    static void finish_failed_test() {
        is_testing_new_credentials = false;
        test_retry_count = 0;
        ESP_LOGE(TAG, "Esgotadas as retentativas de teste Wi-Fi. Restaurando a rede salva.");
        // Volta para as credenciais salvas: o sensor não pode ficar preso na rede testada.
        set_sta_config(StorageManager::config.wifi_ssid, StorageManager::config.wifi_pass);
        EventBus::post(EventDomain::NETWORK, EventId::NET_CONNECTFAIL, nullptr, 0, portMAX_DELAY);
        if (has_saved_ssid()) {
            backoff_ms = BACKOFF_MIN_MS;
            schedule_reconnect(TEST_RETRY_DELAY_MS);
        }
    }
    static void handle_disconnected(uint8_t reason) {
        bool was_connected = sta_connected;
        sta_connected = false;
        StorageManager::disp_connected = false;
        strcpy(StorageManager::current_ip, "0.0.0.0");
        strcpy(StorageManager::central_ip, "0.0.0.0");
        if (was_connected) {
            EventBus::post(EventDomain::NETWORK, EventId::NET_STADISCONNECTED, nullptr, 0, portMAX_DELAY);
        }
        if (scanning) return;  // A reconexão volta ao fim da varredura.
        if (is_testing_new_credentials) {
            // ASSOC_LEAVE é a própria desconexão pedida ao iniciar o teste.
            if (reason == WIFI_REASON_ASSOC_LEAVE) return;
            test_retry_count++;
            ESP_LOGW(TAG, "Tentativa de teste %d/%d falhou (motivo %u).", test_retry_count, MAX_TEST_RETRIES, reason);
            if (test_retry_count < MAX_TEST_RETRIES) {
                schedule_reconnect(TEST_RETRY_DELAY_MS);
            } else {
                finish_failed_test();
            }
            return;
        }
        if (has_saved_ssid()) {
            ESP_LOGW(TAG, "STA desconectado (motivo %u).", reason);
            schedule_reconnect_backoff();
        }
    }
    static void handle_got_ip(const esp_ip4_addr_t& ip) {
        snprintf(StorageManager::current_ip, sizeof(StorageManager::current_ip), IPSTR, IP2STR(&ip));
        ESP_LOGI(TAG, "Conectado à rede STA! IP: %s", StorageManager::current_ip);
        sta_connected = true;
        backoff_ms = BACKOFF_MIN_MS;
        if (reconnect_timer) esp_timer_stop(reconnect_timer);
        StorageManager::disp_connected = true;
        if (is_testing_new_credentials) {
            is_testing_new_credentials = false;
            test_retry_count = 0;
            ESP_LOGI(TAG, "Teste de conexão bem-sucedido! Solicitando gravação na NVS.");
            EventBus::post(EventDomain::NETWORK, EventId::NET_SSIDNEEDCHANGE, &test_config, sizeof(DispConfig), portMAX_DELAY);
        }
        EventBus::post(EventDomain::NETWORK, EventId::NET_STAGOTIP, nullptr, 0, portMAX_DELAY);
    }
    static void handle_reconnect() {
        if (scanning || sta_connected) return;
        if (!is_testing_new_credentials && !has_saved_ssid()) return;
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
            ESP_LOGE(TAG, "esp_wifi_connect falhou: %s", esp_err_to_name(err));
            if (!is_testing_new_credentials) schedule_reconnect_backoff();
        }
    }
    // Roda no event loop padrão do sistema: só repassa para a net_task, sem bloquear.
    static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
        NetCmd cmd;
        if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
            if (!dns_handle) {
                dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
                dns_handle = start_dns_server(&config);
                ESP_LOGI(TAG, "SoftAP Iniciado -> Servidor DNS Captivo ativo na porta 53");
            }
            return;
        }
        if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
            cmd.op = NetOp::WIFI_SCAN_DONE;
        } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
            cmd.op = NetOp::WIFI_DISCONNECTED;
            cmd.reason = static_cast<wifi_event_sta_disconnected_t*>(event_data)->reason;
        } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
            cmd.op = NetOp::WIFI_GOT_IP;
            cmd.ip = static_cast<ip_event_got_ip_t*>(event_data)->ip_info.ip;
        } else {
            return;
        }
        if (xQueueSend(net_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGE(TAG, "Fila da rede cheia; evento Wi-Fi %ld descartado", static_cast<long>(event_id));
        }
    }
    static void net_task(void* arg) {
        NetCmd cmd;
        while (true) {
            if (xQueueReceive(net_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
            switch (cmd.op) {
                case NetOp::WIFI_DISCONNECTED: handle_disconnected(cmd.reason); break;
                case NetOp::WIFI_GOT_IP:       handle_got_ip(cmd.ip); break;
                case NetOp::WIFI_SCAN_DONE:    handle_scan_done(); break;
                case NetOp::RECONNECT:         handle_reconnect(); break;
                case NetOp::EXT:
                    switch (cmd.id) {
                        case EventId::SYS_READYALL:   start_wifi_ap_sta(); break;
                        case EventId::SOC_TRYSCAN:    start_wifi_scan(); break;
                        case EventId::SOC_TRYCONNECT: try_connect_new_wifi(cmd.config); break;
                        case EventId::SOC_DEVSAVED:   restart_device(); break;
                        default: break;
                    }
                    break;
            }
        }
    }
    static void net_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        NetCmd cmd;
        cmd.id = static_cast<EventId>(id);
        switch (cmd.id) {
            case EventId::SYS_READYALL:
            case EventId::SOC_TRYSCAN:
            case EventId::SOC_DEVSAVED:
                break;
            case EventId::SOC_TRYCONNECT:
                if (event_data == nullptr) return;
                memcpy(&cmd.config, event_data, sizeof(DispConfig));
                break;
            default:
                return;
        }
        if (net_queue == nullptr || xQueueSend(net_queue, &cmd, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGE(TAG, "Fila da rede cheia; evento %d descartado", static_cast<int>(id));
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Iniciando NetManager...");
        ESP_ERROR_CHECK(esp_netif_init());
        netif_ap = esp_netif_create_default_wifi_ap();
        netif_sta = esp_netif_create_default_wifi_sta();
        net_queue = xQueueCreate(10, sizeof(NetCmd));
        const esp_timer_create_args_t timer_args = {
            .callback = &reconnect_timer_cb,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_reconnect",
            .skip_unhandled_events = true
        };
        esp_timer_create(&timer_args, &reconnect_timer);
        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr, nullptr));
        xTaskCreate(net_task, "net_task", 4096, nullptr, 3, nullptr);
        EventBus::regHandler(EventDomain::READY, net_event_handler, nullptr);
        EventBus::regHandler(EventDomain::SOCKET, net_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::NET_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}
