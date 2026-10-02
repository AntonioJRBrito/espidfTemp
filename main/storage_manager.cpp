#include "storage_manager.hpp"

static const char* TAG = "StorageManager";

namespace StorageManager {
    DispConfig config;
    DispState state;

    static const char* NVS_NAMESPACE = "disp_store";
    static const char* NVS_KEY_CFG   = "config";
    static const char* NVS_KEY_STATE = "relay_state";

    esp_err_t init() {
        ESP_LOGI(TAG, "Inicializando NVS Flash...");
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_LOGW(TAG, "NVS corrompida ou versão nova. Formatando...");
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Falha crítica ao inicializar NVS Flash: %s", esp_err_to_name(err));
            return err;
        }
        // 1. Gera Identificadores Únicos de Hardware via MAC
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(config.device_mac, sizeof(config.device_mac), "%02X:%02X:%02X:%02X:%02X:%02X", 
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(config.device_id, sizeof(config.device_id), "%02X%02X%02X%02X%02X%02X", 
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        ESP_LOGI(TAG, "Hardware ID: %s | MAC: %s", config.device_id, config.device_mac);
        // 2. Carrega Configurações Salvas na NVS para a RAM
        nvs_handle_t handle;
        err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            size_t required_size = sizeof(DispConfig);
            // Lê o bloco da struct DispConfig salvo
            err = nvs_get_blob(handle, NVS_KEY_CFG, &config, &required_size);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                ESP_LOGI(TAG, "Primeira execução. Gravando configurações padrão na NVS...");
                nvs_set_blob(handle, NVS_KEY_CFG, &config, sizeof(DispConfig));
                nvs_commit(handle);
            } else if (err == ESP_OK) {
                ESP_LOGI(TAG, "Configurações carregadas com sucesso da NVS para a RAM.");
            }

            // Lê o último estado do relé (apenas válido se em modo ON_OFF)
            uint8_t saved_state = 0;
            if (nvs_get_u8(handle, NVS_KEY_STATE, &saved_state) == ESP_OK) {
                state.relay_state = (saved_state != 0);
            }

            nvs_close(handle);
        } else {
            ESP_LOGE(TAG, "Erro ao abrir NVS Namespace: %s", esp_err_to_name(err));
        }

        // 3. Notifica o sistema que o StorageManager está pronto
        EventBus::post(EventDomain::READY, EventId::STO_READY);
        ESP_LOGI(TAG, "StorageManager inicializado. Evento STO_READY publicado.");
        return ESP_OK;
    }

    esp_err_t saveConfig(const DispConfig& new_config) {
        // Atualiza a RAM
        config = new_config;

        // Persiste na NVS
        nvs_handle_t handle;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_set_blob(handle, NVS_KEY_CFG, &config, sizeof(DispConfig));
            if (err == ESP_OK) {
                nvs_commit(handle);
                ESP_LOGI(TAG, "Novas configurações salvas com sucesso na NVS.");
            }
            nvs_close(handle);
        }
        return err;
    }

    void setRelayState(bool new_state) {
        // 1. Atualiza a RAM instantaneamente
        state.relay_state = new_state;

        // 2. Se o dispositivo for retido (ON_OFF), persiste na NVS
        if (config.dev_type == DeviceType::ON_OFF) {
            nvs_handle_t handle;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
                nvs_set_u8(handle, NVS_KEY_STATE, new_state ? 1 : 0);
                nvs_commit(handle);
                nvs_close(handle);
            }
        }

        // 3. Notifica o barramento sobre a mudança no relé
        EventBus::post(EventDomain::STORAGE, EventId::STO_DEVICESAVED, &state.relay_state, sizeof(bool));
    }

    bool isPassValid(const char* password) {
        if (password == nullptr) return false;
        const char* valid_pass = config.use_internal_pass ? config.internal_pass : config.wifi_pass;
        return (strcmp(password, valid_pass) == 0);
    }

    esp_err_t factoryReset() {
        nvs_handle_t handle;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            nvs_erase_all(handle);
            nvs_commit(handle);
            nvs_close(handle);
            ESP_LOGI(TAG, "NVS resetada com sucesso.");
        }
        return err;
    }
}