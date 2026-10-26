#include "net_manager.hpp"

static const char* TAG = "NetManager";
static constexpr uint8_t MAX_TEST_RETRIES = 3;

namespace NetManager {

    struct NetCmd {
        EventId id;
        DispConfig config;
        NetCmd() : id(EventId::NONE) {}
    };

    static QueueHandle_t net_queue = nullptr;
    static esp_netif_t* netif_ap = nullptr;
    static esp_netif_t* netif_sta = nullptr;

    static bool is_testing_new_credentials = false;
    static uint8_t test_retry_count = 0;
    static DispConfig test_config;

    // Buffer compartilhado protegido por mutex
    static char scan_results_buffer[1024] = {0};
    static std::mutex scan_buffer_mutex;

    void get_scan_results(char* dest, size_t max_len) {
        if (!dest || max_len == 0) return;
        std::lock_guard<std::mutex> lock(scan_buffer_mutex);
        strncpy(dest, scan_results_buffer, max_len - 1);
        dest[max_len - 1] = '\0';
    }

    static void configure_mdns() {
        mdns_free();
        esp_err_t err = mdns_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao inicializar mDNS: %s", esp_err_to_name(err));
            return;
        }

        mdns_hostname_set(StorageManager::config.device_name);
        mdns_instance_name_set(StorageManager::config.device_name);
        mdns_service_add(StorageManager::config.device_name, "_http", "_tcp", 80, nullptr, 0);
        ESP_LOGI(TAG, "mDNS configurado: %s.local", StorageManager::config.device_name);
    }

    static void update_softap_config() {
        esp_wifi_deauth_sta(0);
        vTaskDelay(pdMS_TO_TICKS(1000));
        wifi_config_t ap_config = {};
        strncpy(reinterpret_cast<char*>(ap_config.ap.ssid), StorageManager::config.device_name, sizeof(ap_config.ap.ssid) - 1);
        ap_config.ap.ssid_len = strlen(StorageManager::config.device_name);
        ap_config.ap.channel = 1;
        ap_config.ap.authmode = WIFI_AUTH_OPEN;
        ap_config.ap.max_connection = 4;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        configure_mdns();
        ESP_LOGI(TAG, "SoftAP atualizado para novo SSID: %s", StorageManager::config.device_name);
    }

    static void start_wifi_ap_sta() {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

        wifi_config_t ap_config = {};
        strncpy(reinterpret_cast<char*>(ap_config.ap.ssid), StorageManager::config.device_name, sizeof(StorageManager::config.device_name) - 1);
        ap_config.ap.ssid_len = strlen(StorageManager::config.device_name);
        ap_config.ap.channel = 1;
        ap_config.ap.authmode = WIFI_AUTH_OPEN;
        ap_config.ap.max_connection = 4;

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));

        if (strlen(StorageManager::config.wifi_ssid) > 0) {
            wifi_config_t sta_config = {};
            strncpy(reinterpret_cast<char*>(sta_config.sta.ssid), StorageManager::config.wifi_ssid, sizeof(sta_config.sta.ssid) - 1);
            strncpy(reinterpret_cast<char*>(sta_config.sta.password), StorageManager::config.wifi_pass, sizeof(sta_config.sta.password) - 1);
            sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
        }

        ESP_ERROR_CHECK(esp_wifi_start());
        configure_mdns();

        if (strlen(StorageManager::config.wifi_ssid) > 0) {
            esp_wifi_connect();
        }

        EventBus::post(EventDomain::NETWORK, EventId::NET_IFOK, nullptr, 0, portMAX_DELAY);
    }

    static void start_wifi_scan() {
        wifi_scan_config_t scan_config = {};
        scan_config.ssid = nullptr;
        scan_config.bssid = nullptr;
        scan_config.channel = 0;
        scan_config.show_hidden = true;
        scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
        scan_config.scan_time.active.min = 100;
        scan_config.scan_time.active.max = 500;
        ESP_LOGI(TAG, "Iniciando varredura de redes Wi-Fi");
        esp_err_t err = esp_wifi_scan_start(&scan_config, false);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Falha ao iniciar varredura Wi-Fi: %s", esp_err_to_name(err));
        }
    }

    static void try_connect_new_wifi(const DispConfig& req_config) {
        is_testing_new_credentials = true;
        test_retry_count = 0;
        memcpy(&test_config, &req_config, sizeof(DispConfig));

        wifi_config_t sta_config = {};
        strncpy(reinterpret_cast<char*>(sta_config.sta.ssid), req_config.wifi_ssid, sizeof(sta_config.sta.ssid) - 1);
        strncpy(reinterpret_cast<char*>(sta_config.sta.password), req_config.wifi_pass, sizeof(sta_config.sta.password) - 1);
        sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

        esp_wifi_disconnect();
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
        esp_wifi_connect();
        ESP_LOGI(TAG, "Iniciando teste de conexão na rede: %s", req_config.wifi_ssid);
    }

    static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
        if (event_base == WIFI_EVENT) {
            switch (event_id) {
                case WIFI_EVENT_AP_START: {
                    dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
                    start_dns_server(&config);
                    ESP_LOGI(TAG, "SoftAP Iniciado -> Servidor DNS Captivo ativo na porta 53");
                    break;
                }

                case WIFI_EVENT_SCAN_DONE: {
                    uint16_t ap_count = 0;
                    esp_wifi_scan_get_ap_num(&ap_count);
                    ESP_LOGI(TAG, "Scan Completo! Encontradas %d redes.", ap_count);

                    uint16_t max_aps = (ap_count > 60) ? 60 : ap_count;
                    
                    if (max_aps > 0) {
                        wifi_ap_record_t* ap_records = (wifi_ap_record_t*)malloc(sizeof(wifi_ap_record_t) * max_aps);
                        
                        if (ap_records) {
                            esp_wifi_scan_get_ap_records(&max_aps, ap_records);

                            std::lock_guard<std::mutex> lock(scan_buffer_mutex);
                            strcpy(scan_results_buffer, "LIST:");

                            char* unique_ssids[60];
                            int unique_count = 0;

                            for (int i = 0; i < max_aps; i++) {
                                char* current_ssid = (char*)ap_records[i].ssid;
                                
                                if (strlen(current_ssid) == 0) continue; 

                                bool duplicate = false;
                                for (int j = 0; j < unique_count; j++) {
                                    if (strcmp(unique_ssids[j], current_ssid) == 0) {
                                        duplicate = true;
                                        break;
                                    }
                                }

                                if (!duplicate && unique_count < 60) {
                                    unique_ssids[unique_count++] = current_ssid;
                                    
                                    size_t remaining_space = sizeof(scan_results_buffer) - strlen(scan_results_buffer) - 1;
                                    if (remaining_space > strlen(current_ssid) + 1) {
                                        strncat(scan_results_buffer, "\x1F", remaining_space);
                                        strncat(scan_results_buffer, current_ssid, sizeof(scan_results_buffer) - strlen(scan_results_buffer) - 1);
                                    }
                                }
                            }
                            ESP_LOGI(TAG, "Filtro aplicado: %d SSIDs únicos adicionados à lista.", unique_count);
                            free(ap_records);
                        }
                    } else {
                        std::lock_guard<std::mutex> lock(scan_buffer_mutex);
                        strcpy(scan_results_buffer, "LIST:");
                    }

                    EventBus::post(EventDomain::NETWORK, EventId::NET_SCANCOMPLETE, nullptr, 0, portMAX_DELAY);
                    break;
                }

                case WIFI_EVENT_STA_DISCONNECTED: {
                    StorageManager::disp_connected = false;

                    if (is_testing_new_credentials) {
                        test_retry_count++;
                        ESP_LOGW(TAG, "Tentativa de teste %d/%d falhou.", test_retry_count, MAX_TEST_RETRIES);

                        if (test_retry_count < MAX_TEST_RETRIES) {
                            vTaskDelay(pdMS_TO_TICKS(1000));
                            esp_wifi_connect();
                        } else {
                            is_testing_new_credentials = false;
                            test_retry_count = 0;
                            ESP_LOGE(TAG, "Esgotadas as retentativas de teste Wi-Fi.");
                            EventBus::post(EventDomain::NETWORK, EventId::NET_CONNECTFAIL, nullptr, 0, portMAX_DELAY);
                        }
                    } else {
                        esp_wifi_connect();
                    }
                    break;
                }

                default:
                    break;
            }
        } else if (event_base == IP_EVENT) {
            if (event_id == IP_EVENT_STA_GOT_IP) {
                ip_event_got_ip_t* event = static_cast<ip_event_got_ip_t*>(event_data);
                ESP_LOGI(TAG, "Conectado à rede STA! IP: " IPSTR, IP2STR(&event->ip_info.ip));
                StorageManager::disp_connected = true;

                if (is_testing_new_credentials) {
                    is_testing_new_credentials = false;
                    test_retry_count = 0;
                    ESP_LOGI(TAG, "Teste de conexão bem-sucedido! Solicitando gravação na NVS.");
                    EventBus::post(EventDomain::NETWORK, EventId::NET_SSIDNEEDCHANGE, &test_config, sizeof(DispConfig), portMAX_DELAY);
                }
            }
        }
    }

    static void net_task(void* arg) {
        NetCmd cmd;
        while (true) {
            if (xQueueReceive(net_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                switch (cmd.id) {
                    case EventId::SYS_READYALL:
                        start_wifi_ap_sta();
                        break;
                    case EventId::SOC_TRYSCAN:
                        start_wifi_scan();
                        break;
                    case EventId::SOC_TRYCONNECT:
                        try_connect_new_wifi(cmd.config);
                        break;
                    case EventId::SOC_DEVSAVED:
                        update_softap_config();
                        break;
                    default:
                        break;
                }
            }
        }
    }

    static void net_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        NetCmd cmd;
        cmd.id = static_cast<EventId>(id);

        if (cmd.id == EventId::SOC_TRYCONNECT && event_data != nullptr) {
            memcpy(&cmd.config, event_data, sizeof(DispConfig));
        }

        if (net_queue != nullptr) {
            xQueueSend(net_queue, &cmd, portMAX_DELAY);
        }
    }

    esp_err_t init() {
        ESP_LOGI(TAG, "Iniciando NetManager...");

        ESP_ERROR_CHECK(esp_netif_init());

        netif_ap = esp_netif_create_default_wifi_ap();
        netif_sta = esp_netif_create_default_wifi_sta();

        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr, nullptr));

        net_queue = xQueueCreate(8, sizeof(NetCmd));
        xTaskCreate(net_task, "net_task", 4096, nullptr, 3, nullptr);

        EventBus::regHandler(EventDomain::READY, net_event_handler, nullptr);
        EventBus::regHandler(EventDomain::SOCKET, net_event_handler, nullptr);

        EventBus::post(EventDomain::READY, EventId::NET_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}