#include "storage_manager.hpp"

static const char* TAG = "STORAGE_MANAGER";
static const char* NVS_NAMESPACE = "disp_store";
static const char* KEY_WIFI_SSID = "w_ssid";
static const char* KEY_WIFI_PASS = "w_pass";
static const char* KEY_DEV_NAME  = "d_name";
static const char* KEY_DEV_TYPE  = "d_type";
static const char* KEY_DEV_BTN   = "d_btn";
static const char* KEY_DEV_TIMER = "d_timer";
static const char* KEY_DEV_UPASS = "d_upass";
static const char* KEY_DEV_IPASS = "d_ipass";
static const char* KEY_RELAY_ST  = "relay_st";
namespace StorageManager {
    struct StorageCmd {
        EventId id;
        union Payload {
            DispConfig config;
            DispState state;
            Payload() {}
            ~Payload() {}
        } payload;
        StorageCmd() : id(EventId::NONE) {}
    };
    DispConfig config;
    DispState state;
    bool disp_connected = false;
    char current_ip[16] = "0.0.0.0";
    char central_ip[16] = "0.0.0.0";
    static QueueHandle_t storage_queue = nullptr;
    static SemaphoreHandle_t nvs_mutex = nullptr;
    static void init_device_identity() {
        uint8_t mac[6];
        esp_efuse_mac_get_default(mac);
        snprintf(config.device_mac, sizeof(config.device_mac), 
                 "%02X:%02X:%02X:%02X:%02X:%02X", 
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(config.device_id, sizeof(config.device_id), 
                 "%02X%02X%02X%02X%02X%02X", 
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    static void save_wifi_to_nvs(const DispConfig& new_config) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                bool need_commit = false;
                if (strcmp(config.wifi_ssid, new_config.wifi_ssid) != 0) {
                    nvs_set_str(handle, KEY_WIFI_SSID, new_config.wifi_ssid);
                    strncpy(config.wifi_ssid, new_config.wifi_ssid, sizeof(config.wifi_ssid) - 1);
                    need_commit = true;
                }
                if (strcmp(config.wifi_pass, new_config.wifi_pass) != 0) {
                    nvs_set_str(handle, KEY_WIFI_PASS, new_config.wifi_pass);
                    strncpy(config.wifi_pass, new_config.wifi_pass, sizeof(config.wifi_pass) - 1);
                    need_commit = true;
                }
                if (need_commit) {
                    nvs_commit(handle);
                    ESP_LOGI(TAG, "Credenciais Wi-Fi salvas na NVS.");
                }
                nvs_close(handle);
            } else {
                ESP_LOGE(TAG, "Falha ao abrir namespace NVS para Wi-Fi.");
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_WIFISAVED, nullptr, 0, portMAX_DELAY);
    }
    static void save_dev_params_to_nvs(const DispConfig& new_config) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                bool need_commit = false;
                if (strcmp(config.device_name, new_config.device_name) != 0) {
                    nvs_set_str(handle, KEY_DEV_NAME, new_config.device_name);
                    strncpy(config.device_name, new_config.device_name, sizeof(config.device_name) - 1);
                    need_commit = true;
                }
                if (config.dev_type != new_config.dev_type) {
                    nvs_set_u8(handle, KEY_DEV_TYPE, static_cast<uint8_t>(new_config.dev_type));
                    config.dev_type = new_config.dev_type;
                    need_commit = true;
                }
                if (config.btn_type != new_config.btn_type) {
                    nvs_set_u8(handle, KEY_DEV_BTN, static_cast<uint8_t>(new_config.btn_type));
                    config.btn_type = new_config.btn_type;
                    need_commit = true;
                }
                if (config.timer_time_sec != new_config.timer_time_sec) {
                    nvs_set_u32(handle, KEY_DEV_TIMER, new_config.timer_time_sec);
                    config.timer_time_sec = new_config.timer_time_sec;
                    need_commit = true;
                }
                if (config.use_internal_pass != new_config.use_internal_pass) {
                    nvs_set_u8(handle, KEY_DEV_UPASS, new_config.use_internal_pass ? 1 : 0);
                    config.use_internal_pass = new_config.use_internal_pass;
                    need_commit = true;
                }
                if (strcmp(config.internal_pass, new_config.internal_pass) != 0) {
                    nvs_set_str(handle, KEY_DEV_IPASS, new_config.internal_pass);
                    strncpy(config.internal_pass, new_config.internal_pass, sizeof(config.internal_pass) - 1);
                    need_commit = true;
                }
                if (need_commit) {
                    nvs_commit(handle);
                    ESP_LOGI(TAG, "Parâmetros do dispositivo salvos na NVS.");
                }
                nvs_close(handle);
            } else {
                ESP_LOGE(TAG, "Falha ao abrir namespace NVS para Parâmetros.");
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_DEVSAVED, nullptr, 0, portMAX_DELAY);
    }
    static void save_relay_to_nvs(bool new_state) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            if (state.relay_state != new_state) {
                nvs_handle_t handle;
                if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                    if (nvs_set_u8(handle, KEY_RELAY_ST, new_state ? 1 : 0) == ESP_OK) {
                        nvs_commit(handle);
                        state.relay_state = new_state;
                        ESP_LOGI(TAG, "Estado do relé (%d) salvo na NVS.", new_state);
                        EventBus::post(EventDomain::STORAGE, EventId::STO_RELAYSAVED, nullptr, 0, portMAX_DELAY);
                    }
                    nvs_close(handle);
                }
            }
            xSemaphoreGive(nvs_mutex);
        }
    }
    static void execute_factory_reset() {
        ESP_LOGW(TAG, "[DEBUG] 3. execute_factory_reset() chamado. Aguardando nvs_mutex...");
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            ESP_LOGW(TAG, "[DEBUG] 4. Mutex obtido! Formatando NVS...");
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_erase_all(handle);
                nvs_commit(handle);
                nvs_close(handle);
            }
            init_device_identity();
            snprintf(config.device_name, sizeof(config.device_name), "DOF_%s", config.device_id);
            config.dev_type = DeviceType::ON_OFF;
            config.btn_type = ButtonType::SWITCH_BUTTON;
            config.timer_time_sec = 10;
            config.use_internal_pass = false;
            config.wifi_ssid[0] = '\0';
            config.wifi_pass[0] = '\0';
            config.internal_pass[0] = '\0';
            state.relay_state = false;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_set_str(handle, KEY_WIFI_SSID, config.wifi_ssid);
                nvs_set_str(handle, KEY_WIFI_PASS, config.wifi_pass);
                nvs_set_str(handle, KEY_DEV_NAME, config.device_name);
                nvs_set_u8(handle, KEY_DEV_TYPE, static_cast<uint8_t>(config.dev_type));
                nvs_set_u8(handle, KEY_DEV_BTN, static_cast<uint8_t>(config.btn_type));
                nvs_set_u32(handle, KEY_DEV_TIMER, config.timer_time_sec);
                nvs_set_u8(handle, KEY_DEV_UPASS, 0);
                nvs_set_str(handle, KEY_DEV_IPASS, config.internal_pass);
                nvs_set_u8(handle, KEY_RELAY_ST, 0);
                nvs_commit(handle);
                nvs_close(handle);
                ESP_LOGI(TAG, "Factory reset concluído.");
            }
            xSemaphoreGive(nvs_mutex);
            ESP_LOGW(TAG, "[DEBUG] 5. NVS gravada e Mutex liberado.");
        }
        ESP_LOGW(TAG, "[DEBUG] 6. Disparando STO_DEVSAVED para a rede...");
        EventBus::post(EventDomain::STORAGE, EventId::STO_RELAYSAVED, nullptr, 0, portMAX_DELAY);
        EventBus::post(EventDomain::STORAGE, EventId::STO_DEVSAVED, nullptr, 0, portMAX_DELAY);
    }
    static void storage_task(void* arg) {
        StorageCmd cmd;
        while (true) {
            if (xQueueReceive(storage_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                if (cmd.id == EventId::OTA_FACTORYRESET) {
                    ESP_LOGW(TAG, "[DEBUG] 2. storage_task: Evento lido da fila com sucesso!");
                }
                switch (cmd.id) {
                    case EventId::SYS_READYALL:
                        EventBus::post(EventDomain::STORAGE, EventId::STO_COMPLETE, nullptr, 0, portMAX_DELAY);
                        break;
                    case EventId::NET_SSIDNEEDCHANGE:
                        save_wifi_to_nvs(cmd.payload.config);
                        break;
                    case EventId::SOC_DEVNEEDCHANGE:
                        save_dev_params_to_nvs(cmd.payload.config);
                        break;
                    case EventId::DEV_RELAYCHANGE:
                        save_relay_to_nvs(cmd.payload.state.relay_state);
                        break;
                    case EventId::WEB_RELAYNEEDCHANGE:
                        save_relay_to_nvs(cmd.payload.state.relay_state);
                        break;
                    case EventId::HUE_RELAYNEEDCHANGE:
                        save_relay_to_nvs(cmd.payload.state.relay_state);
                        break;
                    case EventId::OTA_FACTORYRESET:
                        execute_factory_reset();
                        break;
                    default:
                        break;
                }
            }
        }
    }
    static void storage_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        if (static_cast<EventId>(id) == EventId::OTA_FACTORYRESET) {
            ESP_LOGW(TAG, "[DEBUG] 1. storage_event_handler: EventBus entregou o evento ao Storage!");
        }
        StorageCmd cmd;
        cmd.id = static_cast<EventId>(id);
        if ((cmd.id == EventId::NET_SSIDNEEDCHANGE || cmd.id == EventId::SOC_DEVNEEDCHANGE) && event_data != nullptr) {
            memcpy(&cmd.payload.config, event_data, sizeof(DispConfig));
        } 
        else if (cmd.id == EventId::DEV_RELAYCHANGE && event_data != nullptr) {
            const DispState* st = static_cast<const DispState*>(event_data);
            cmd.payload.state.relay_state = st->relay_state;
        }
        else if (cmd.id == EventId::WEB_RELAYNEEDCHANGE && event_data != nullptr) {
            const bool* st = static_cast<const bool*>(event_data);
            cmd.payload.state.relay_state = *st;
        }
        else if (cmd.id == EventId::HUE_RELAYNEEDCHANGE && event_data != nullptr) {
            const bool* st = static_cast<const bool*>(event_data);
            cmd.payload.state.relay_state = *st;
        }
        xQueueSend(storage_queue, &cmd, portMAX_DELAY);
    }
    esp_err_t init() {
        ESP_LOGI(TAG, "Iniciando StorageManager...");
        nvs_mutex = xSemaphoreCreateMutex();
        if (!nvs_mutex) return ESP_ERR_NO_MEM;
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
        if (err != ESP_OK) return err;
        init_device_identity();
        snprintf(config.device_name, sizeof(config.device_name), "DOF_%s", config.device_id);
        config.dev_type = DeviceType::ON_OFF;
        config.btn_type = ButtonType::SWITCH_BUTTON;
        config.timer_time_sec = 10;
        config.use_internal_pass = false;
        config.wifi_ssid[0] = '\0';
        config.wifi_pass[0] = '\0';
        config.internal_pass[0] = '\0';
        state.relay_state = false;
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            bool need_commit = false;
            size_t size = 0;
            size = sizeof(config.wifi_ssid);
            if (nvs_get_str(handle, KEY_WIFI_SSID, config.wifi_ssid, &size) != ESP_OK) {
                nvs_set_str(handle, KEY_WIFI_SSID, config.wifi_ssid);
                need_commit = true;
            }
            size = sizeof(config.wifi_pass);
            if (nvs_get_str(handle, KEY_WIFI_PASS, config.wifi_pass, &size) != ESP_OK) {
                nvs_set_str(handle, KEY_WIFI_PASS, config.wifi_pass);
                need_commit = true;
            }
            size = sizeof(config.device_name);
            if (nvs_get_str(handle, KEY_DEV_NAME, config.device_name, &size) != ESP_OK) {
                nvs_set_str(handle, KEY_DEV_NAME, config.device_name);
                need_commit = true;
            }
            uint8_t dev_type_val = 0;
            if (nvs_get_u8(handle, KEY_DEV_TYPE, &dev_type_val) == ESP_OK) {
                config.dev_type = static_cast<DeviceType>(dev_type_val);
            } else {
                nvs_set_u8(handle, KEY_DEV_TYPE, static_cast<uint8_t>(config.dev_type));
                need_commit = true;
            }
            uint8_t btn_type_val = 0;
            if (nvs_get_u8(handle, KEY_DEV_BTN, &btn_type_val) == ESP_OK) {
                config.btn_type = static_cast<ButtonType>(btn_type_val);
            } else {
                nvs_set_u8(handle, KEY_DEV_BTN, static_cast<uint8_t>(config.btn_type));
                need_commit = true;
            }
            if (nvs_get_u32(handle, KEY_DEV_TIMER, &config.timer_time_sec) != ESP_OK) {
                nvs_set_u32(handle, KEY_DEV_TIMER, config.timer_time_sec);
                need_commit = true;
            }
            uint8_t upass_val = 0;
            if (nvs_get_u8(handle, KEY_DEV_UPASS, &upass_val) == ESP_OK) {
                config.use_internal_pass = (upass_val != 0);
            } else {
                nvs_set_u8(handle, KEY_DEV_UPASS, config.use_internal_pass ? 1 : 0);
                need_commit = true;
            }
            size = sizeof(config.internal_pass);
            if (nvs_get_str(handle, KEY_DEV_IPASS, config.internal_pass, &size) != ESP_OK) {
                nvs_set_str(handle, KEY_DEV_IPASS, config.internal_pass);
                need_commit = true;
            }
            uint8_t saved_relay = 0;
            if (nvs_get_u8(handle, KEY_RELAY_ST, &saved_relay) == ESP_OK) {
                state.relay_state = (saved_relay != 0);
            } else {
                nvs_set_u8(handle, KEY_RELAY_ST, 0);
                need_commit = true;
            }
            if (need_commit) {
                nvs_commit(handle);
                ESP_LOGI(TAG, "Chaves padrão gravadas na NVS.");
            }
            nvs_close(handle);
        }
        storage_queue = xQueueCreate(8, sizeof(StorageCmd));
        xTaskCreate(storage_task, "storage_task", 3072, nullptr, 3, nullptr);
        EventBus::regHandler(EventDomain::READY, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::NETWORK, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::WEB, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::DEVICE, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::OTA, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::SOCKET, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::HUE, storage_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::STO_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}