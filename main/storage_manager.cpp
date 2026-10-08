#include "storage_manager.hpp"

static const char* TAG = "STORAGE_MANAGER";
static const char* NVS_NAMESPACE = "disp_store";
static const char* NVS_KEY_CONFIG = "config";
static const char* NVS_KEY_RELAY  = "relay_st";
namespace StorageManager {
    struct StorageCmd {
        EventId id;
        union Payload {
            DispConfig config;
            bool relay_state;
            Payload() {}
            ~Payload() {}
        } payload;
        StorageCmd() : id(EventId::NONE) {}
    };
    DispConfig config;
    DispState state;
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
    static void save_config_to_nvs(const DispConfig& new_config) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                if (nvs_set_blob(handle, NVS_KEY_CONFIG, &new_config, sizeof(DispConfig)) == ESP_OK) {
                    nvs_commit(handle);
                    config = new_config;
                    ESP_LOGI(TAG, "Configuracoes salvas na NVS com sucesso.");
                } else {
                    ESP_LOGE(TAG, "Falha ao gravar blob de configuracoes na NVS.");
                }
                nvs_close(handle);
            } else {
                ESP_LOGE(TAG, "Falha ao abrir namespace NVS para configuracoes.");
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_CREDENTIALSAVED, nullptr, 0, portMAX_DELAY);
    }
    static void save_relay_to_nvs(bool new_state) {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            if (state.relay_state != new_state) {
                nvs_handle_t handle;
                if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                    if (nvs_set_u8(handle, NVS_KEY_RELAY, new_state ? 1 : 0) == ESP_OK) {
                        nvs_commit(handle);
                        state.relay_state = new_state;
                        ESP_LOGI(TAG, "Estado do rele (%d) salvo na NVS.", new_state);
                    } else {
                        ESP_LOGE(TAG, "Falha ao gravar estado do rele na NVS.");
                    }
                    nvs_close(handle);
                } else {
                    ESP_LOGE(TAG, "Falha ao abrir namespace NVS para o rele.");
                }
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_RELAYSAVED, nullptr, 0, portMAX_DELAY);
    }
    static void execute_factory_reset() {
        if (xSemaphoreTake(nvs_mutex, portMAX_DELAY) == pdTRUE) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_erase_all(handle);
                nvs_commit(handle);
                nvs_close(handle);
            }
            state.relay_state = false;
            DispConfig default_cfg;
            init_device_identity();
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                if (nvs_set_blob(handle, NVS_KEY_CONFIG, &default_cfg, sizeof(DispConfig)) == ESP_OK &&
                    nvs_set_u8(handle, NVS_KEY_RELAY, 0) == ESP_OK) {
                    nvs_commit(handle);
                    config = default_cfg;
                    ESP_LOGI(TAG, "Factory reset concluido e gravado na NVS.");
                }
                nvs_close(handle);
            }
            xSemaphoreGive(nvs_mutex);
        }
        EventBus::post(EventDomain::STORAGE, EventId::STO_RELAYSAVED, nullptr, 0, portMAX_DELAY);
        EventBus::post(EventDomain::STORAGE, EventId::STO_RESETCOMPLETE, nullptr, 0, portMAX_DELAY);
    }
    static void storage_task(void* arg) {
        StorageCmd cmd;
        while (true) {
            if (xQueueReceive(storage_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                switch (cmd.id) {
                    case EventId::READY_ALL:
                        ESP_LOGI(TAG, "READY_ALL recebido. Notificando STO_COMPLETE...");
                        EventBus::post(EventDomain::STORAGE, EventId::STO_COMPLETE, nullptr, 0, portMAX_DELAY);
                        break;
                    case EventId::STO_CREDENTIALCHANGE:
                        save_config_to_nvs(cmd.payload.config);
                        break;
                    case EventId::STO_RELAYCHANGE:
                        save_relay_to_nvs(cmd.payload.relay_state);
                        break;
                    case EventId::STO_FACTORYRESET:
                        execute_factory_reset();
                        break;
                    default:
                        break;
                }
            }
        }
    }
    static void storage_event_handler(void* arg, esp_event_base_t base, int32_t id, void* event_data) {
        StorageCmd cmd;
        cmd.id = static_cast<EventId>(id);
        if (cmd.id == EventId::STO_CREDENTIALCHANGE && event_data != nullptr) {
            memcpy(&cmd.payload.config, event_data, sizeof(DispConfig));
        } 
        else if (cmd.id == EventId::STO_RELAYCHANGE && event_data != nullptr) {
            const DispState* st = static_cast<const DispState*>(event_data);
            cmd.payload.relay_state = st->relay_state;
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
        nvs_handle_t handle;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            size_t size = sizeof(DispConfig);
            if (nvs_get_blob(handle, NVS_KEY_CONFIG, &config, &size) == ESP_ERR_NVS_NOT_FOUND) {
                nvs_set_blob(handle, NVS_KEY_CONFIG, &config, sizeof(DispConfig));
                nvs_commit(handle);
            }
            uint8_t saved_relay = 0;
            if (nvs_get_u8(handle, NVS_KEY_RELAY, &saved_relay) == ESP_OK) {
                state.relay_state = (saved_relay != 0);
            }
            nvs_close(handle);
        }
        storage_queue = xQueueCreate(8, sizeof(StorageCmd));
        xTaskCreate(storage_task, "storage_task", 3072, nullptr, 3, nullptr);
        EventBus::regHandler(EventDomain::READY, storage_event_handler, nullptr);
        EventBus::regHandler(EventDomain::STORAGE, storage_event_handler, nullptr);
        EventBus::post(EventDomain::READY, EventId::STO_READY, nullptr, 0, portMAX_DELAY);
        return ESP_OK;
    }
}