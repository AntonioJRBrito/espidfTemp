#include "net_manager.hpp"

static const char* TAG = "NetManager";

namespace NetManager
{
    static esp_netif_t* netif_ap = nullptr;
    static esp_netif_t* netif_sta = nullptr;
    static dns_server_handle_t dns_handle = NULL;
    static esp_err_t initMDNS() {
        ESP_LOGI(TAG, "Inicializando mDNS...");
        esp_err_t err = mdns_init();
        if (err != ESP_OK) {ESP_LOGE(TAG, "Falha ao inicializar mDNS: %s", esp_err_to_name(err));return err;}
        char mdsHost[64];
        if (StorageManager::config.device_name[0] != '\0') {
            snprintf(mdsHost, sizeof(mdsHost), "DOF_%s", StorageManager::config.device_name);
        } else {
            snprintf(mdsHost, sizeof(mdsHost), "DOF_%s", StorageManager::config.device_id);
        }
        mdns_hostname_set(mdsHost);
        mdns_instance_name_set("DispOnOff");
        mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
        ESP_LOGI(TAG, "mDNS inicializado: %s.local", mdsHost);
        return ESP_OK;
    }
    static void onWifiEvent(void*, esp_event_base_t base, int32_t id, void* data) {
        switch (id) {
            case WIFI_EVENT_AP_START: {
                ESP_LOGI(TAG, "AP iniciado. Levantando Servidor DNS para Captive Portal...");
                dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
                dns_handle = start_dns_server(&config);
                break;
            }
            case WIFI_EVENT_AP_STOP: {
                ESP_LOGW(TAG, "AP parado. Parando DNS...");
                if (dns_handle) {
                    stop_dns_server(dns_handle);
                    dns_handle = NULL;
                }
                break;
            }
            case WIFI_EVENT_STA_START: {
                ESP_LOGI(TAG, "Interface STA iniciada.");
                break;
            }
            case WIFI_EVENT_STA_DISCONNECTED: {
                ESP_LOGW(TAG, "STA Desconectada.");
                break;
            }
            case WIFI_EVENT_AP_STACONNECTED: {
                wifi_event_ap_staconnected_t* info = (wifi_event_ap_staconnected_t*)data;
                ESP_LOGI(TAG, "Celular/PC conectou no AP (AID=%u)", info->aid);
                break;
            }
            case WIFI_EVENT_AP_STADISCONNECTED: {
                wifi_event_ap_stadisconnected_t* info = (wifi_event_ap_stadisconnected_t*)data;
                ESP_LOGI(TAG, "Celular/PC desconectou do AP (AID=%u)", info->aid);
                break;
            }
            default:
                break;
        }
    }
    static void onIPEvent(void*, esp_event_base_t base, int32_t id, void* data) {
        if (id == IP_EVENT_STA_GOT_IP) {
            ip_event_got_ip_t* event = (ip_event_got_ip_t*)data;
            ESP_LOGI(TAG, "STA Conectada à rede local! IP obtido: " IPSTR, IP2STR(&event->ip_info.ip));
        }
    }
    static esp_err_t startAP() {
        ESP_ERROR_CHECK(esp_netif_init());
        netif_ap  = esp_netif_create_default_wifi_ap();
        netif_sta = esp_netif_create_default_wifi_sta();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiEvent, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, &onIPEvent, nullptr));
        wifi_config_t ap_cfg{};
        char SSIDname[64];
        if (StorageManager::config.device_name[0] != '\0') {
            snprintf(SSIDname, sizeof(SSIDname), "DOF_%s", StorageManager::config.device_name);
        } else {
            snprintf(SSIDname, sizeof(SSIDname), "DOF_%s", StorageManager::config.device_id);
        }
        strncpy((char*)ap_cfg.ap.ssid, SSIDname, sizeof(ap_cfg.ap.ssid) - 1);
        ap_cfg.ap.channel = 1;
        ap_cfg.ap.max_connection = 4;
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGI(TAG, "Wi-Fi Iniciado. AP SSID: %s", ap_cfg.ap.ssid);
        initMDNS();
        return ESP_OK;
    }
    static void onEventReadyBus(void*, esp_event_base_t base, int32_t id, void*) {
        if (static_cast<EventId>(id) == EventId::READY_ALL) {
            if (startAP() != ESP_OK) {
                ESP_LOGE(TAG, "Falha ao iniciar infraestrutura de Wi-Fi.");
            } else {
                vTaskDelay(pdMS_TO_TICKS(300));
                EventBus::post(EventDomain::NETWORK, EventId::NET_IFOK);
                ESP_LOGI(TAG, "-> NET_IFOK publicado");
            }
        }
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando NetManager...");
        EventBus::regHandler(EventDomain::READY, &onEventReadyBus, nullptr);
        EventBus::post(EventDomain::READY, EventId::NET_READY);
        return ESP_OK;
    }
}